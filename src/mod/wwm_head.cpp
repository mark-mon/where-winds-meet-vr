// WWM head tracking (replaces the SO6 head_tracking.cpp; same interface, head_tracking.h).
//
// Game thread: PerspectiveCamera::SetTransform (wwm_camera.cpp) of the main camera calls HeadApplyTransform, which
// returns the game's camera transform multiplied by the head pose (Mono: head centre; Stereo: the LEFT eye, so the
// game's own pass is the exact left eye). BuildProjection of the main projection camera calls HeadApplyProjection,
// which substitutes the headset's frustum (Mono: union of both eyes; Stereo: the left eye).
// Each game frame's pose is recorded with the camera position it produced; at Present the frame is matched
// exactly through the camera position the renderer uploaded (per-view block c18, wwm_stereo.cpp).
//
// SetTransform argument = the VIEW matrix (world -> camera), 12 floats, row-vector 4x3: rows 0-2 = transposed
// rotation (column k = camera axis k in world space), row 3 = translation (-pos . axis). The camera's world
// transform is stored at +0x40 (rows right, up, back, position). Messiah's view space is right-handed, -Z forward,
// Y up - the same as OpenXR, so head poses apply without mirroring. World units: metres. (verified, test 025)
#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include "head_tracking.h"
#include "xr_runtime.h"
#include "vrmath.h"
#include "config.h"
#include "vrkit_input.h"
#include "log.h"
#include "wwm_stereo.h"

namespace so6vr {
bool D12Active();

float g_headWorldScale = 1.0f;   // config WorldScale is SO6's; metres per game unit handled here (1 = metres)
int g_headDebugAxes = 0;         // config HeadDebugAxes: log the basis once per 10 s

namespace {
struct V3 { float x, y, z; };
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 Norm(V3 a) { float l = sqrtf(Dot(a, a)); return l > 1e-8f ? a * (1.0f / l) : V3{0, 0, 1}; }

// view matrix -> camera axes (right, up, back) and position in world space
void ReadBasis(const float* m, V3& R, V3& U, V3& F, V3& P) {
    R = {m[0], m[3], m[6]}; U = {m[1], m[4], m[7]}; F = {m[2], m[5], m[8]};
    V3 t{m[9], m[10], m[11]};
    P = (R * t.x + U * t.y + F * t.z) * -1.0f;
}
void WriteBasis(float* m, V3 R, V3 U, V3 F, V3 P) {
    m[0] = R.x; m[1] = U.x; m[2] = F.x; m[3] = R.y; m[4] = U.y; m[5] = F.y;
    m[6] = R.z; m[7] = U.z; m[8] = F.z;
    m[9] = -Dot(P, R); m[10] = -Dot(P, U); m[11] = -Dot(P, F);
}

// Recentre (F9): yaw + position reference in XR space.
std::atomic<bool> g_recenterRequested{true};   // recentre on the first head-tracked frame
bool g_haveRef = false;
float g_refYaw = 0; XrVector3f g_refPos{0, 0, 0};
float YawOf(const XrQuaternionf& q) {
    float fx = -2.0f * (q.x * q.z + q.w * q.y);
    float fz = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
    return std::atan2(-fx, -fz);
}
XrPosef ApplyRecenter(const XrPosef& p) {
    if (!g_haveRef) return p;
    float c = std::cos(-g_refYaw * 0.5f), s = std::sin(-g_refYaw * 0.5f);
    XrPosef o; const XrQuaternionf& q = p.orientation;
    o.orientation = {c * q.x + s * q.z, c * q.y + s * q.w, c * q.z - s * q.x, c * q.w - s * q.y};
    float dx = p.position.x - g_refPos.x, dy = p.position.y - g_refPos.y, dz = p.position.z - g_refPos.z;
    float cy = std::cos(-g_refYaw), sy = std::sin(-g_refYaw);
    o.position = {cy * dx + sy * dz, dy, -sy * dx + cy * dz};
    return o;
}

struct Rec { HeadFrame hf; V3 pos; bool used; V3 gpos; V3 back, right; };
constexpr int kHist = 16;
std::mutex g_m;
Rec g_hist[kHist] = {};
int g_next = 0;
uint64_t g_seq = 0;
// The frustum the main camera is rendered with this game frame (set in HeadApplyTransform, used by BuildProjection)
XrFovf g_curFov{}; bool g_curFovValid = false;
// stats
std::atomic<uint64_t> s_applied{0}, s_noPose{0}, s_matched{0}, s_fallback{0}, s_missing{0}, s_projSet{0};
float s_lastPos[3] = {};
} // namespace

int g_symmetricFov = 1;   // config SymmetricFov
bool HeadStereoActive() { return g_config.activeMode == Config::Native && g_stereoReplay != 0; }
// The game camera is posed per eye (that eye's pose + lens) instead of the head centre: the DX11 replay (StereoReplay),
// and in DX12 mode the alternate-eye modes (AFR, Stereo Rebuild) and the big 3D screen. StereoReplay is a DX11 key that
// DX12 configs do not contain, so gating these on it alone left them without an eye label (hf.afrEye1 = 0): they fell
// back to the flat screen unless "StereoReplay = 1" was added by hand. DX12 two-pass native stereo without the 3D screen
// keeps the head-centre camera as before (its right eye is the replay's offset).
extern int g_afr, g_win3d;
int g_afrEyes = 1;   // config / live AfrEyesWithoutReplay (0.10.53: default 1; 0 = 0.10.51: AFR / Stereo Rebuild need StereoReplay = 1, else flat screen)
bool HeadEyesActive() {
    if (g_config.activeMode != Config::Native) return false;
    if (g_stereoReplay != 0) return true;
    return D12Active() && ((g_afrEyes && g_afr != 0) || g_win3d != 0);
}

// Game thread, SetTransform of the main camera. Returns true with the head-posed transform in `out`.
int g_debugGameEye = 0;
// Alternate-eye rendering (RenderMode = AFR): the game's own pass renders the left eye in one game frame and the
// right eye in the next; there is no second pass. The record of each frame says which eye it was.
int g_afr = 0;
// Big 3D screen (JJ 2026-12-05 rule: every 3D screen gets "Lean to look around", on by default)
std::atomic<float> g_winPixScale{0.0f}; float g_winRes = 1.0f;   // WINSIZE: render height factor while the 3D screen is on (0 = off); config Window3DResolution
float GameVFovDeg(); int g_winGameView = 1;   // WINGAMEFOV: config / live.txt Window3DGameView
int g_win3d = 0, g_winLean = 1; float g_winDist = 2.5f, g_winWidth = 3.2f;
float g_peekG[3], g_peekH[3]; bool g_peekOk = false;
// positions of the last head-tracked frame: the game's own and the one given to the camera (diagnostic)
bool HeadPeekPositions(const float*, float g[3], float h[3]) { if (!g_peekOk) return false; memcpy(g, g_peekG, 12); memcpy(h, g_peekH, 12); return true; }

bool D12SceneOtherCamera();
std::atomic<float> g_gameCam[3]; std::atomic<uint64_t> g_gameCamTick{0};
bool HeadGameCamera(float pos[3]) { if (GetTickCount64() - g_gameCamTick.load(std::memory_order_relaxed) > 1000) return false; for (int i = 0; i < 3; ++i) pos[i] = g_gameCam[i].load(std::memory_order_relaxed); return true; }
int g_flatCombo = 1;   // config FlatToggleCombo: L3 + LT on the gamepad toggles flat screen <-> 3D (menu_options.cpp)
int g_titleFlat = 1;   // config TitleFlat: title / login screens (camera at the origin) are shown on the flat screen
std::atomic<bool> g_titleNow{false};
bool HeadTitleNow() { return g_titleNow.load(std::memory_order_relaxed); }
// ===================================================================================================================
// Head aim (config AimWith = Head; panel, HUD page). While the aim combo is held (LT + RT, g_aimHeld):
//   - the VIEW no longer follows the game camera's rotation: it keeps the basis the camera had when the aim began
//     (B0) and your head on top of it, so the picture is as steady as your head;
//   - the GAME CAMERA is steered to where the head looks, with the right stick the game reads (vrkit input
//     override): the game aims along its camera, so the arrow goes where you look. The game's own aim code, aim
//     assist and skills stay as they are - the mod only moves the stick;
//   - your own right stick turns B0 (the view) instead, the aim follows;
//   - the HUD panel (crosshair) is drawn where the game camera really points (HeadAimHudDir), so it shows where
//     the arrow will go while the camera is still catching up.
// After release the camera is steered back to B0 (so the view does not jump when it follows the camera again) and
// the stick is given back after at most 1.5 s.
// Modelled on the Horizon Forbidden West mod (camera = base + head, view undoes what the camera really has), but
// with the stick as the only way in: this game's look-angle code is not known.
// The camera's answer to the stick (degrees per second at full deflection, and its sign) is measured while it runs.
std::atomic<bool> g_aimHeld{false};          // LT + RT held (menu_options.cpp, once per frame)
namespace {
std::atomic<bool> s_haHud{false}; std::atomic<float> s_haDir[3];
struct HeadAimSt {
    int st = 0;                       // 0 off, 1 aiming, 2 returning
    V3 R0{}, U0{}, F0{};              // the view's basis while aiming
    V3 pR{}, pU{}, pG{}; bool havePrev = false;
    float hx[3] = {}, hy[3] = {};     // the stick of the last calls (the camera answers late)
    double nY = 0, dY = 0, nP = 0, dP = 0;   // camera rate / stick, yaw and pitch
    float iX = 0, iY = 0;
    LARGE_INTEGER t{}; ULONGLONG tRel = 0, tLog = 0;
    // mouse steering: degrees the camera turns per mouse count (signed), sums for measuring it, and what is left over
    float mgY = 0.10f, mgP = -0.10f; double scY = 0, saY = 0, scP = 0, saP = 0; float remX = 0, remY = 0; int sentX = 0, sentY = 0;
    double sumE = 0, maxE = 0; int n = 0;
} s_ha;
V3 RotAbout(V3 v, V3 ax, float a) { const float c = cosf(a), sn = sinf(a); V3 cr = Cross(ax, v); const float d = Dot(ax, v) * (1 - c); return V3{v.x * c + cr.x * sn + ax.x * d, v.y * c + cr.y * sn + ax.y * d, v.z * c + cr.z * sn + ax.z * d}; }
}
// XR thread: where the HUD panel belongs while head aim runs, as a direction in the head's own axes (x right, y up,
// -z forward).
bool HeadAimHudDir(float d[3]) { if (!s_haHud.load(std::memory_order_relaxed)) return false; for (int i = 0; i < 3; ++i) d[i] = s_haDir[i].load(std::memory_order_relaxed); return true; }

// Game thread, per main-camera transform. Rl/Ul/Fl: the basis the view will be built on (replaced while aiming);
// R/U/F: the game camera's own axes (F = back); hq: the head's orientation (recentred).
static void HeadAimStep(V3& Rl, V3& Ul, V3& Fl, V3 R, V3 U, V3 F, const XrQuaternionf& hq) {
    HeadAimSt& a = s_ha;
    LARGE_INTEGER now, qf; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&qf);
    float dt = a.t.QuadPart ? float(double(now.QuadPart - a.t.QuadPart) / double(qf.QuadPart)) : 0.0f; a.t = now;
    if (dt > 0.2f) { dt = 0.0f; if (a.st) { a.st = 0; s_haHud = false; vrkit::input::SetRightStickOverride(false, 0, 0); LOGI("head aim: off (the camera was away for a while: title, menu scene or loading)"); } }
    const ULONGLONG tick = GetTickCount64();
    const bool want = g_config.aimWith == 1 && g_aimHeld.load(std::memory_order_relaxed) && !vrkit::input::GameInputBlocked();
    if (a.st == 0) {
        if (!want) { a.havePrev = false; s_haHud = false; return; }
        a.st = 1; a.R0 = Rl; a.U0 = Ul; a.F0 = Fl; a.havePrev = false; a.iX = a.iY = 0; a.sumE = a.maxE = 0; a.n = 0; a.tLog = tick;
        for (int i = 0; i < 3; ++i) a.hx[i] = a.hy[i] = 0;
        if (a.dY <= 0) { a.dY = 0.5; a.nY = 150.0 * 0.5; a.dP = 0.5; a.nP = 100.0 * 0.5; }   // first guess: 150 / 100 degrees per second at full stick
        a.remX = a.remY = 0; a.scY = a.saY = a.scP = a.saP = 0; a.sentX = a.sentY = 0;
        LOGI("head aim: on, steering by %s (camera per mouse count: yaw %.4f pitch %.4f deg; per full stick: yaw %.0f pitch %.0f deg/s)", g_config.aimSteer == 0 ? "mouse" : "stick", a.mgY, a.mgP, a.nY / a.dY, a.nP / a.dP);
    }
    if (a.st == 1 && !want) { a.st = 2; a.tRel = tick; a.iX = a.iY = 0; LOGI("head aim: released - camera goes back to the view's direction (while aiming: error mean %.2f, max %.2f deg over %d frames; rate yaw %.0f pitch %.0f deg/s per full stick)", a.n ? a.sumE / a.n : 0.0, a.maxE, a.n, a.nY / a.dY, a.nP / a.dP); }
    else if (a.st == 2 && want) { a.st = 1; a.sumE = a.maxE = 0; a.n = 0; }
    const V3 up{0, 1, 0};
    // your own right stick turns the view
    { float ux = 0, uy = 0;
      if (a.st == 1 && dt > 0 && vrkit::input::UserRightStick(&ux, &uy)) {
          auto dz = [](float v) { const float d = 0.2f; return fabsf(v) < d ? 0.0f : (v - (v > 0 ? d : -d)) / (1 - d); };
          ux = dz(ux); uy = dz(uy);
          if (ux != 0) {   // about the world's up, towards the basis' right for a stick to the right
              const float ang = ux * 1.9f * dt;   // 110 degrees per second
              V3 f1 = RotAbout(a.F0 * -1.0f, up, ang); const float sgn = Dot(f1 - a.F0 * -1.0f, a.R0) >= 0 ? 1.0f : -1.0f;
              a.R0 = Norm(RotAbout(a.R0, up, sgn * ang)); a.U0 = Norm(RotAbout(a.U0, up, sgn * ang)); a.F0 = Norm(RotAbout(a.F0, up, sgn * ang));
          }
          if (uy != 0 && !g_config.horizonLock) {
              const float b = uy * 1.2f * dt; const float c = cosf(b), sn = sinf(b);
              V3 nF = a.F0 * c - a.U0 * sn, nU = a.U0 * c + a.F0 * sn;
              if (fabsf(Dot(nF, up)) < 0.97f) { a.F0 = Norm(nF); a.U0 = Norm(nU); }
          }
      } }
    Rl = a.R0; Ul = a.U0; Fl = a.F0;
    // where the camera should point, and where it points, in the camera's own axes
    vm::Quat q{hq.x, hq.y, hq.z, hq.w}; float r[9]; vm::QuatToMat3(q, r);
    const V3 vR = Rl * r[0] + Ul * r[3] + Fl * r[6], vU = Rl * r[1] + Ul * r[4] + Fl * r[7], vB = Rl * r[2] + Ul * r[5] + Fl * r[8];
    const V3 T = a.st == 1 ? vB * -1.0f : a.F0 * -1.0f;
    const V3 Rg = Norm(R), Ug = Norm(U), G = Norm(F) * -1.0f;
    const float tx = Dot(T, Rg), ty = Dot(T, Ug), tz = Dot(T, G);
    const float ey = atan2f(tx, tz) * 57.29578f, ep = atan2f(ty, sqrtf(tx * tx + tz * tz)) * 57.29578f;   // + = target right / up of the camera
    // how the camera answered the stick of two calls ago
    if (a.havePrev && dt > 0) {
        const float gx = Dot(G, a.pR), gy = Dot(G, a.pU), gz = Dot(G, a.pG);
        const float wy = atan2f(gx, gz) * 57.29578f / dt, wp = atan2f(gy, sqrtf(gx * gx + gz * gz)) * 57.29578f / dt;
        const float sx = a.hx[2], sy = a.hy[2];
        if (fabsf(wy) < 1500 && fabsf(wp) < 1500) {
            if (fabsf(sx) > 0.3f) { a.nY = a.nY * 0.98 + double(sx) * wy; a.dY = a.dY * 0.98 + double(sx) * sx; }
            if (fabsf(sy) > 0.3f) { a.nP = a.nP * 0.98 + double(sy) * wp; a.dP = a.dP * 0.98 + double(sy) * sy; }
        }
    }
    if (a.havePrev && g_config.aimSteer == 0) {
        // mouse: decayed sums of the counts sent and of the angle the camera moved; their ratio does not depend on
        // how many frames the game takes to answer
        const float gx = Dot(G, a.pR), gy = Dot(G, a.pU), gz = Dot(G, a.pG);
        const float my = atan2f(gx, gz) * 57.29578f, mp = atan2f(gy, sqrtf(gx * gx + gz * gz)) * 57.29578f;
        a.scY = a.scY * 0.9 + a.sentX; a.saY = a.saY * 0.9 + my; a.scP = a.scP * 0.9 + a.sentY; a.saP = a.saP * 0.9 + mp;
        auto upd = [](float& g, double sc, double sa) { if (fabs(sc) < 25) return; double r = sa / sc; if (fabs(r) < 0.004 || fabs(r) > 1.5) return; g += 0.1f * (float(r) - g); };
        upd(a.mgY, a.scY, a.saY); upd(a.mgP, a.scP, a.saP);
    }
    a.pR = Rg; a.pU = Ug; a.pG = G; a.havePrev = true;
    auto gain = [](double n, double d) { double g = n / d; if (fabs(g) < 30) g = g < 0 ? -30 : 30; if (fabs(g) > 900) g = g < 0 ? -900 : 900; return float(g); };
    const float gY = gain(a.nY, a.dY), gP = gain(a.nP, a.dP);
    auto cmd = [&](float e, float g, float& integ) {
        if (fabsf(e) < 0.08f) { integ = 0; return 0.0f; }
        const float lam = 7.0f;                                 // 1/s: the error halves about every 0.1 s
        float sdem = lam * e / g;                               // stick for the wanted rate
        integ += (e < -2 ? -2 : e > 2 ? 2 : e) * dt * 3.0f * lam / g;   // pushes through the game's dead zone near the target
        if (integ > 0.35f) integ = 0.35f; if (integ < -0.35f) integ = -0.35f;
        sdem += integ;
        return sdem < -1 ? -1.0f : sdem > 1 ? 1.0f : sdem;
    };
    const float sx = cmd(ey, gY, a.iX), sy = cmd(ep, gP, a.iY);
    a.hx[2] = a.hx[1]; a.hx[1] = a.hx[0]; a.hx[0] = sx; a.hy[2] = a.hy[1]; a.hy[1] = a.hy[0]; a.hy[0] = sy;
    const float err = sqrtf(ey * ey + ep * ep);
    if (a.st == 2 && (err < 1.0f || tick - a.tRel > 1500)) {
        a.st = 0; s_haHud = false; vrkit::input::SetRightStickOverride(false, 0, 0);
        LOGI("head aim: off (camera %.2f deg from the view's direction after %llu ms)", err, (unsigned long long)(tick - a.tRel));
        return;
    }
    if (g_config.aimSteer == 0) {
        // Mouse (default): a mouse count turns the camera by a fixed angle - no dead zone, no acceleration, no rate to
        // integrate - so the error is sent as counts directly, a third of it per frame (the game answers a frame or
        // two late). The game's own right stick is held at zero; yours turns the view (above).
        vrkit::input::SetRightStickOverride(true, 0, 0);
        a.sentX = a.sentY = 0;
        DWORD pid = 0; HWND fg = GetForegroundWindow(); if (fg) GetWindowThreadProcessId(fg, &pid);
        if (pid == GetCurrentProcessId()) {   // never into another program's window
            auto cnt = [](float e, float g, float& rem) { float c = 0.33f * e / (fabsf(g) < 0.004f ? (g < 0 ? -0.004f : 0.004f) : g) + rem; if (c > 400) c = 400; if (c < -400) c = -400; const int n = int(c < 0 ? c - 0.5f : c + 0.5f); rem = c - n; if (rem > 1) rem = 1; if (rem < -1) rem = -1; return n; };
            const int cx = cnt(ey, a.mgY, a.remX), cy = cnt(ep, a.mgP, a.remY);
            if (cx || cy) {
                INPUT mi{}; mi.type = INPUT_MOUSE; mi.mi.dx = cx; mi.mi.dy = cy; mi.mi.dwFlags = MOUSEEVENTF_MOVE;
                const UINT okN = SendInput(1, &mi, sizeof(mi)); a.sentX = cx; a.sentY = cy;
                static ULONGLONG tDiag = 0;
                if (tick - tDiag >= 2000) { tDiag = tick; CURSORINFO ci{}; ci.cbSize = sizeof(ci); GetCursorInfo(&ci); wchar_t cls[64] = L""; GetClassNameW(fg, cls, 64); RECT clip{}; GetClipCursor(&clip);
                    LOGI("head aim: mouse: SendInput -> %u (err %lu), cursor %s at %ld %ld, clip %ld %ld %ld %ld, foreground window class %ls", okN, okN ? 0UL : GetLastError(), (ci.flags & CURSOR_SHOWING) ? "shown" : "hidden", ci.ptScreenPos.x, ci.ptScreenPos.y, clip.left, clip.top, clip.right, clip.bottom, cls); }
            }
        }
    } else
    vrkit::input::SetRightStickOverride(true, sx, sy);
    if (a.st == 1) {
        a.sumE += err; if (err > a.maxE) a.maxE = err; a.n++;
        // the HUD panel: the camera's direction in the head's axes
        s_haDir[0].store(Dot(G, vR), std::memory_order_relaxed); s_haDir[1].store(Dot(G, vU), std::memory_order_relaxed); s_haDir[2].store(Dot(G, vB), std::memory_order_relaxed);
        s_haHud = true;
        if (tick - a.tLog >= 2000) { a.tLog = tick; LOGI("head aim: error now %.2f deg (yaw %.2f pitch %.2f), mean %.2f max %.2f over %d frames | %s | stick %.2f %.2f, per full stick yaw %.0f pitch %.0f deg/s | mouse counts %d %d, per count yaw %.4f pitch %.4f deg", err, ey, ep, a.n ? a.sumE / a.n : 0.0, a.maxE, a.n, g_config.aimSteer == 0 ? "mouse" : "stick", sx, sy, gY, gP, a.sentX, a.sentY, a.mgY, a.mgP); }
    } else s_haHud = false;
}

bool HeadApplyTransform(const float* in, float* out) {
    if (!HeadTrackedMode()) { g_curFovValid = false; return false; }
    // Title and login screens: the camera sits at the world's origin. They are a 2D screen with a backdrop: no head
    // pose, the game's own field of view, and (no head record for the frame) the headset shows the flat screen
    // with the whole picture including the text at its edges.
    {   // where the game has this camera (dx12_scene.cpp compares the frame's matrices with it)
        V3 R0, U0, F0, P0; ReadBasis(in, R0, U0, F0, P0);
        g_gameCam[0].store(P0.x, std::memory_order_relaxed); g_gameCam[1].store(P0.y, std::memory_order_relaxed); g_gameCam[2].store(P0.z, std::memory_order_relaxed); g_gameCamTick.store(GetTickCount64(), std::memory_order_relaxed);
        const bool title = g_titleFlat && fabsf(in[9]) + fabsf(in[10]) + fabsf(in[11]) <= 4.0f;
        // A scene drawn by another camera than this one (character creator / wardrobe: a portrait camera with a long
        // lens films the character, dx12_scene.cpp): flat screen like the title.
        const bool locked = D12Active() && D12SceneOtherCamera();
        static int was = 0; const int st = title ? 1 : locked ? 2 : 0;
        if (st != was) { was = st; LOGI("head: %s", st == 1 ? "camera at the origin (title / login): flat screen" : st == 2 ? "another camera draws the scene (character creator / wardrobe): flat screen" : "camera in the world: head tracking"); }
        g_titleNow.store(title || locked, std::memory_order_relaxed);
        if (title || locked) {
            // no head record may stand for these frames: a camera that does not move would find the old ones by its
            // position for ever (test 255: the creator went on in 3D with the last head pose)
            if (locked) { std::lock_guard<std::mutex> lk(g_m); for (Rec& r : g_hist) r.hf.seq = 0; }
            g_curFovValid = false; return false;
        }
    }
    XrView views[2];
    if (!XrLocateEyesForGameFrame(views)) { s_noPose++; g_curFovValid = false; return false; }
    // Symmetric frustum (SymmetricFov, default on): the game's deferred passes rebuild positions from depth as if
    // the frustum were centred; with a headset's off-centre eye frusta the shadows slide with the head. Both eyes
    // render the same centred frustum that covers both real ones; the headset layer is submitted with that FOV.
    const XrView realViews[2] = {views[0], views[1]};   // the headset's real eyes (recentre, head record)
    bool winNow = false; XrPosef winPose{}; float winTan[2][4] = {}, winSize[2] = {};
    if (g_win3d && HeadEyesActive() && g_haveRef) {
        // WINDOW: the seat = where the view was last recentred (head point + level heading). The screen stands g_winDist in
        // front of it at eye height. Each virtual eye looks straight ahead along the seat heading from the real eye's
        // position (lean on) or from the seat +- half the eye distance (lean off); its lens passes through the screen's edges.
        const float W = g_winWidth, H = g_winWidth * 9.0f / 16.0f, D = g_winDist;
        const float cy = std::cos(g_refYaw), sy = std::sin(g_refYaw);
        auto toLocal = [&](float x, float y, float z) { return XrVector3f{cy * x + sy * z + g_refPos.x, y + g_refPos.y, -sy * x + cy * z + g_refPos.z}; };
        const XrQuaternionf seatQ{0, std::sin(g_refYaw * 0.5f), 0, std::cos(g_refYaw * 0.5f)};
        const float ipd = std::sqrt((views[1].pose.position.x - views[0].pose.position.x) * (views[1].pose.position.x - views[0].pose.position.x) +
                                    (views[1].pose.position.y - views[0].pose.position.y) * (views[1].pose.position.y - views[0].pose.position.y) +
                                    (views[1].pose.position.z - views[0].pose.position.z) * (views[1].pose.position.z - views[0].pose.position.z));
        // WINGAMEFOV (hags15, JJ: "when it's running in the window, the game returns to its normal field of view"): the
        // screen shows the game's OWN flat view - its vertical angle (BuildProjection input, GameVFovDeg; aiming zoom
        // included), 16:9 - instead of the screen's own angle. The picture is a virtual window T*D wide at distance D
        // (T = tan of half the game's horizontal angle); head lean is scaled room -> picture by k = T*D / (W/2), the eye
        // offsets stay real (as the AC mods' set view angle). Window3DGameView 0 = the screen's own angle (true window).
        float TV = 0.5f * H / D, k = 1.0f;
        { const float gv = GameVFovDeg();
          if (g_winGameView && gv > 10.0f && gv < 120.0f) { TV = tanf(gv * 0.5f * 0.01745329f); k = TV * D / (0.5f * H); } }
        const float T = TV * 16.0f / 9.0f;
        float cx = 0, cyy = 0, cz = 0;   // head centre in the seat frame (lean), scaled by k below
        if (g_winLean) {
            const float dx = 0.5f * (views[0].pose.position.x + views[1].pose.position.x) - g_refPos.x;
            const float dy = 0.5f * (views[0].pose.position.y + views[1].pose.position.y) - g_refPos.y;
            const float dz = 0.5f * (views[0].pose.position.z + views[1].pose.position.z) - g_refPos.z;
            cx = cy * dx - sy * dz; cyy = dy; cz = sy * dx + cy * dz;
        }
        bool ok = true; float winTv = 0;
        for (int e = 0; e < 2; ++e) {
            float ex, ey, ez;
            if (g_winLean) {   // the real eye in the seat frame = head centre x k + the eye's own offset
                const float dx = views[e].pose.position.x - g_refPos.x, dy = views[e].pose.position.y - g_refPos.y, dz = views[e].pose.position.z - g_refPos.z;
                ex = cy * dx - sy * dz; ey = dy; ez = sy * dx + cy * dz;
                ex += (k - 1.0f) * cx; ey += (k - 1.0f) * cyy; ez += (k - 1.0f) * cz;
            } else { ex = (e ? 0.5f : -0.5f) * ipd; ey = 0; ez = 0; }
            const float dist = D + ez;
            if (dist < 0.2f) { ok = false; break; }   // leaning through the screen
            winTan[e][0] = (-T * D - ex) / dist; winTan[e][1] = (T * D - ex) / dist;
            winTan[e][2] = (TV * D - ey) / dist;  winTan[e][3] = (-TV * D - ey) / dist;
            views[e].pose.orientation = seatQ;
            views[e].pose.position = toLocal(ex, ey, ez);
            // WINFIXED (hags11, JJ: "moving around and warping with head movements"): the game renders ONE fixed,
            // centred frustum that holds the screen from any eye within +-20 cm sideways, +-15 cm up/down and 35 cm
            // forward of the seat; each eye's exact window (winTan) is cropped out of it by the XR thread. Before, the
            // frustum was the eye's exact window made symmetric: its shape changed with every lean, the mod resized the
            // game window to follow it every ~2 s (log 17:21:46-54), and picture / crop disagreed in between.
            // WINSIZE (hags14): margins 15 cm sideways, 10 cm up/down, 30 cm forward (was 20 / 15 / 35) - fewer pixels.
            // (margins in room metres, scaled by k like the lean: the frustum's SHAPE does not depend on the game's angle,
            // so aiming zoom never resizes the game window)
            const float dz = D - 0.30f * k > 0.3f ? D - 0.30f * k : 0.3f;
            const float th = (T * D + 0.15f * k) / dz, tv = (TV * D + 0.10f * k) / dz;
            views[e].fov = {-atanf(th), atanf(th), atanf(tv), -atanf(tv)};
            winTv = tv;
        }
        if (ok) {
            winNow = true; winPose.orientation = seatQ; winPose.position = toLocal(0, 0, -D); winSize[0] = W; winSize[1] = H;
            static float s_said = 0; if (fabsf(s_said - (W * 7 + D)) > 1e-3f) { s_said = W * 7 + D;
                LOGI("window: big 3D screen %.2f x %.2f m at %.2f m, lean %s, left eye tangents %.3f..%.3f x %.3f..%.3f", W, H, D, g_winLean ? "on" : "off",
                     winTan[0][0], winTan[0][1], winTan[0][3], winTan[0][2]); }
        } else { views[0] = realViews[0]; views[1] = realViews[1]; }
        // WINSIZE (hags14, JJ: "not render anything more than what the flat game renders"): the game picture only has to
        // fill the screen's angle at the headset's own sharpness, so its height = headset height x (this frustum's vertical
        // tangent span / the headset eye's). render_res.cpp applies it (x Window3DResolution); ~2.4x fewer rows at 2.5 m.
        // (with the game's own angle: the screen part (2 TV of the picture) must get the rows the PHYSICAL screen covers
        // in the headset, H / D of tangent; the whole picture is tv / TV of that)
        const float span = tanf(realViews[0].fov.angleUp) - tanf(realViews[0].fov.angleDown);
        float kp = (ok && span > 0.2f && TV > 0.01f) ? (H / D) / span * (winTv / TV) : 0.0f;
        g_winPixScale.store(kp > 1.0f ? 1.0f : kp, std::memory_order_relaxed);
        { static float said = -1; if (ok && fabsf(said - TV) > 0.02f) { said = TV;
            LOGI("window: screen shows %.1f x %.1f deg (%s), lean x%.2f, picture height x%.2f of the headset's", 2 * atanf(T) * 57.29578f, 2 * atanf(TV) * 57.29578f,
                 k != 1.0f ? "the game's own view" : "the screen's own angle", k, kp); } }
    } else g_winPixScale.store(0.0f, std::memory_order_relaxed);
    if (g_symmetricFov) {
        float h = 0, v = 0;
        for (int e = 0; e < 2; ++e) {
            h = std::fmax(h, std::fmax(-views[e].fov.angleLeft, views[e].fov.angleRight));
            v = std::fmax(v, std::fmax(-views[e].fov.angleDown, views[e].fov.angleUp));
        }
        for (int e = 0; e < 2; ++e) views[e].fov = {-h, h, v, -v};
    }


    XrPosef head;
    head.orientation = realViews[0].pose.orientation;
    head.position = {(realViews[0].pose.position.x + realViews[1].pose.position.x) * 0.5f, (realViews[0].pose.position.y + realViews[1].pose.position.y) * 0.5f,
                     (realViews[0].pose.position.z + realViews[1].pose.position.z) * 0.5f};
    {   // entering the world (the camera leaves the origin of the title / login screens): recentre. The first
        // recentre happens at the title screen, often before the headset is on the head (headset test 6: the
        // reference was at floor level, the whole game was seen from 2.5 m above the game camera).
        static bool wasWorld = false;
        bool nowWorld = fabsf(in[9]) + fabsf(in[10]) + fabsf(in[11]) > 4.0f;
        if (nowWorld && !wasWorld) { g_recenterRequested = true; LOGI("head: world camera active -> recentre"); }
        wasWorld = nowWorld;
    }
    if (g_recenterRequested.exchange(false)) {
        g_refYaw = YawOf(head.orientation); g_refPos = head.position; g_haveRef = true;
        LOGI("head: view recentred (yaw %.1f deg, pos %.2f %.2f %.2f m)", g_refYaw * 57.29578f, g_refPos.x, g_refPos.y, g_refPos.z);
    }
    const XrPosef layerPose = head;
    const bool stereo = HeadEyesActive();
    // pose the game camera renders with: the left eye (stereo) or the head centre (mono)
    // DebugGameEye = 1: the game's own pass renders the RIGHT eye's view. Its image (eye_left.bmp of a dump) is then
    // the ground truth for what the replay must produce as the right eye (same scene, live.txt switch between dumps).
    const int afrEye = (stereo && g_afr) ? int((g_seq + 1) & 1) : -1;   // g_seq is only written on this thread
    XrPosef renderPose = stereo ? views[afrEye >= 0 ? afrEye : (g_debugGameEye ? 1 : 0)].pose : head;
    renderPose = ApplyRecenter(renderPose);

    XrFovf fov;
    if (stereo) fov = views[afrEye >= 0 ? afrEye : 0].fov;
    else {
        fov.angleLeft = std::fmin(views[0].fov.angleLeft, views[1].fov.angleLeft);
        fov.angleRight = std::fmax(views[0].fov.angleRight, views[1].fov.angleRight);
        fov.angleUp = std::fmax(views[0].fov.angleUp, views[1].fov.angleUp);
        fov.angleDown = std::fmin(views[0].fov.angleDown, views[1].fov.angleDown);
    }

    // game basis (F = the camera's BACK axis, +Z), levelled: keep yaw + position, the head supplies pitch and roll
    V3 R, U, F, P; ReadBasis(in, R, U, F, P);
    V3 up{0, 1, 0};
    V3 Fl = Norm(V3{F.x, 0, F.z});
    if (!g_config.horizonLock) Fl = Norm(F);
    V3 Ul = g_config.horizonLock ? up : Norm(U);
    V3 Rl = Norm(Cross(Ul, Fl));
    if (Dot(Rl, R) < 0) Rl = Rl * -1.0f;   // keep the game's handedness
    if (!g_config.horizonLock) Ul = Norm(Cross(Fl, Rl)) * (Dot(Cross(Fl, Rl), U) < 0 ? -1.0f : 1.0f);

    if (!winNow) HeadAimStep(Rl, Ul, Fl, R, U, F, ApplyRecenter(head).orientation);   // (not on the 3D screen: head turns never move the camera there)   // head aim: the view keeps its own basis, the camera is steered
    // head rotation in camera-local axes: the game's view space has the same axes as OpenXR's
    vm::Quat q{renderPose.orientation.x, renderPose.orientation.y, renderPose.orientation.z, renderPose.orientation.w};
    float r[9]; vm::QuatToMat3(q, r);       // column-vector: local' = r * local
    // new axes = r's columns expressed in the levelled basis
    V3 nR = Rl * r[0] + Ul * r[3] + Fl * r[6];
    V3 nU = Rl * r[1] + Ul * r[4] + Fl * r[7];
    V3 nF = Rl * r[2] + Ul * r[5] + Fl * r[8];
    float s = g_headWorldScale * g_config.worldScale;   // World scale slider: head movement (and, in wwm_stereo.cpp, the eye separation) in game units
    V3 hp{renderPose.position.x * s, renderPose.position.y * s, renderPose.position.z * s};
    V3 nP = P + Rl * hp.x + Ul * hp.y + Fl * hp.z;
    WriteBasis(out, nR, nU, nF, nP);

    HeadFrame hf{};
    hf.pose = layerPose; hf.fov = fov; hf.afrEye1 = afrEye + 1;
    { extern std::atomic<int> g_afrEyeNow; g_afrEyeNow.store(afrEye > 0 ? 1 : 0, std::memory_order_relaxed); }
    for (int e = 0; e < 2; ++e) { hf.eyePose[e] = views[e].pose; hf.eyeFov[e] = views[e].fov; }
    if (winNow) { hf.window = true; hf.winPose = winPose; memcpy(hf.winSize, winSize, sizeof winSize); memcpy(hf.winTan, winTan, sizeof winTan); }
    {
        std::lock_guard<std::mutex> lk(g_m);
        hf.seq = ++g_seq;
        g_hist[g_next] = {hf, nP, false, P, nF, nR};
        g_next = (g_next + 1) % kHist;
        g_curFov = fov; g_curFovValid = true;
    }
    s_lastPos[0] = nP.x; s_lastPos[1] = nP.y; s_lastPos[2] = nP.z;
    g_peekG[0] = P.x; g_peekG[1] = P.y; g_peekG[2] = P.z; g_peekH[0] = nP.x; g_peekH[1] = nP.y; g_peekH[2] = nP.z; g_peekOk = true;
    s_applied++;
    if (g_headDebugAxes) {
        static uint64_t last = 0;
        if (GetTickCount64() - last > 10000) { last = GetTickCount64();
            LOGI("head: game R(%.3f %.3f %.3f) U(%.3f %.3f %.3f) F(%.3f %.3f %.3f) P(%.2f %.2f %.2f) -> F'(%.3f %.3f %.3f) P'(%.2f %.2f %.2f)",
                 R.x, R.y, R.z, U.x, U.y, U.z, F.x, F.y, F.z, P.x, P.y, P.z, nF.x, nF.y, nF.z, nP.x, nP.y, nP.z); }
    }
    return true;
}

// Game thread, BuildProjection of the main projection camera: the headset frustum (angles in radians, positive).
bool HeadApplyProjection(float& l, float& r, float& d, float& u) {
    if (!HeadTrackedMode() || !g_curFovValid) return false;
    l = -g_curFov.angleLeft; r = g_curFov.angleRight; d = -g_curFov.angleDown; u = g_curFov.angleUp;
    s_projSet++;
    return true;
}

// ---- head_tracking.h interface ----
bool HeadTrackInstall() { return true; }
bool HeadTrackPrePrepare(uintptr_t) { return false; }
void HeadTrackPostPrepare(uintptr_t) {}
bool HeadTrackTakeRenderView(float*) { return false; }
bool HeadTrackRecenterRef(float& yaw, XrVector3f& pos) { if (!g_haveRef) return false; yaw = g_refYaw; pos = g_refPos; return true; }
void HeadTrackRequestRecenter() { g_recenterRequested.store(true); }
void HeadTrackNotePresent() {}

static const Rec* FindRec(const float cam[3], const float* fwd, const float* right);
uint64_t g_lastTakenSeq = 0;
std::atomic<uint64_t> s_lagSum{0}, s_lagN{0}, s_lagMax{0};
bool HeadTrackFindFrame(const float*, HeadFrame& out) {
    float cam[3], vp[16];
    if (!StereoFrameView(cam, vp)) return false;
    float fw[3], rt[3];
    float lf = sqrtf(vp[12] * vp[12] + vp[13] * vp[13] + vp[14] * vp[14]), lr = sqrtf(vp[0] * vp[0] + vp[1] * vp[1] + vp[2] * vp[2]);
    if (lf < 1e-6f || lr < 1e-6f) return false;
    for (int i = 0; i < 3; ++i) { fw[i] = vp[12 + i] / lf; rt[i] = vp[i] / lr; }
    std::lock_guard<std::mutex> lk(g_m);
    static float lastCam[3] = {}, lastFw[3] = {};
    const bool sameFrame = memcmp(lastCam, cam, 12) == 0 && memcmp(lastFw, fw, 12) == 0;   // asked twice per frame
    if (sameFrame && g_lastTakenSeq) { for (int k = 0; k < kHist; ++k) if (g_hist[k].hf.seq == g_lastTakenSeq) { out = g_hist[k].hf; return true; } }
    const Rec* rc = FindRec(cam, fw, rt); if (!rc) return false;
    g_lastTakenSeq = rc->hf.seq; memcpy(lastCam, cam, 12); memcpy(lastFw, fw, 12);
    uint64_t lag = g_seq - rc->hf.seq; s_lagSum += lag; s_lagN++; if (lag > s_lagMax.load()) s_lagMax = lag;
    out = rc->hf; return true;
}

// Is this camera position one the head tracking gave the main camera recently? (identifies the main per-view block)
// Also returns the projection scale that record's frustum gives: |x row| and |y row| of the VP (off-centre incl.).
// The head record of the frame whose constants carry camera position 'cam'. The game's position constant is its
// OWN camera position (gpos) until the mod's fix replaces it by the head-tracked one (pos): accept either, nearest
// first. (Before 0.9.9 this was "within 0.5 m of pos": it worked only while the head stayed near the centre.)
// With fwd/right (unit world vectors from the frame's view-projection rows) the ORIENTATION decides between
// records at nearly the same place: a head turning on the spot moves the eye by millimetres per frame, less than
// the precision of a position solved from float32 matrices at world coordinates of thousands - position alone
// picked records several frames off, and the frame was shown with that wrong pose ("the picture catches up a
// moment later, the border shows", headset test 6).
extern int g_d12Test;
std::atomic<uint64_t> s_mOrder{0}, s_mAhead{0}, s_mBehind{0}, s_mN{0}; double s_mBest = 0, s_mNext = 0, s_mWorst = 0;
static const Rec* FindRec(const float cam[3], const float* fwd, const float* right) {
    float tol = 0.02f + 4e-6f * (fabsf(cam[0]) + fabsf(cam[1]) + fabsf(cam[2]));
    const Rec* best = nullptr; double bs = 1e30;
    if (fwd && g_d12Test != 9) {
        // Present: which record is the frame being shown? The DIRECTION vectors decide, compared as vectors: the
        // game copies the mod's view matrix into its constants unchanged, so the right record agrees to about 1e-7
        // while the neighbouring frames differ by the headset's tracking noise at least (1e-4). Before 0.10.19 the
        // measure was 1 - cos(angle) - quadratic, blind below 3e-4 rad - and records at or before the last one
        // taken were excluded: with a still head the NEWEST record won, and as soon as the game had set up frame
        // N+1 before frame N was presented (the mod's GPU wait at the game's next submit, 0.10.17) every frame
        // was labelled with the pose of the frame after it, for good. The headset then re-projected every picture
        // from the wrong pose: the world shook whenever the head moved (headset test of 0.10.18).
        float rp[3]; { float k = right[0] * fwd[0] + right[1] * fwd[1] + right[2] * fwd[2]; float l = 0; for (int j = 0; j < 3; ++j) { rp[j] = right[j] - k * fwd[j]; l += rp[j] * rp[j]; } l = sqrtf(l); if (l > 1e-6f) for (int j = 0; j < 3; ++j) rp[j] /= l; }
        struct C { const Rec* rc; double sc; }; C c[kHist]; int n = 0; double second = 1e30;
        for (int k = 0; k < kHist; ++k) {
            const Rec& rc = g_hist[k]; if (!rc.hf.seq) continue;
            float dx = rc.pos.x - cam[0], dy = rc.pos.y - cam[1], dz = rc.pos.z - cam[2], d = dx * dx + dy * dy + dz * dz;
            float lim = 4.0f * tol; if (d > lim * lim) continue;
            auto diff2 = [](const V3& a, const float* b) { double p = 0, m = 0; const float v[3] = { a.x, a.y, a.z }; for (int j = 0; j < 3; ++j) { double x = double(v[j]) - b[j], y = double(v[j]) + b[j]; p += x * x; m += y * y; } return p < m ? p : m; };
            double sc = (diff2(rc.back, fwd) + diff2(rc.right, rp)) / 1e-12 + double(d) / 1e-3;
            c[n++] = C{ &rc, sc };
            if (sc < bs) { second = bs; bs = sc; } else if (sc < second) second = sc;
        }
        if (!n) goto byGamePos;
        // equal within the noise (a head held perfectly still, a fake head): frames are presented in the order they were set up
        uint64_t lo = ~0ull, hi = 0; const Rec* rlo = nullptr; const Rec* rhi = nullptr;
        for (int i = 0; i < n; ++i) { if (c[i].sc > bs + 0.25) continue; uint64_t q = c[i].rc->hf.seq; if (q > g_lastTakenSeq && q < lo) { lo = q; rlo = c[i].rc; } if (q >= hi) { hi = q; rhi = c[i].rc; } }
        best = rlo ? rlo : rhi;
        s_mN++; s_mBest += bs; if (second < 1e29) s_mNext += second < 1e6 ? second : 1e6;
        if (best->hf.seq != g_lastTakenSeq + 1) s_mOrder++;
        if (best->hf.seq == g_seq) s_mAhead++; else s_mBehind++;
        return best;
    }
    for (int k = 1; k <= kHist; ++k) {   // newest first: equal scores keep the newest
        const Rec& rc = g_hist[(g_next - k + kHist) % kHist]; if (!rc.hf.seq) continue;
        float dx = rc.pos.x - cam[0], dy = rc.pos.y - cam[1], dz = rc.pos.z - cam[2], d = dx * dx + dy * dy + dz * dz;
        float lim = fwd ? 4.0f * tol : tol;
        if (d > lim * lim) continue;
        // frames are presented in the order they were set up: never step back behind the last presented one
        if (fwd && rc.hf.seq <= g_lastTakenSeq && g_seq - g_lastTakenSeq < uint64_t(kHist)) continue;
        double sc = double(d) / 1e-3;
        if (fwd) {
            double df = fabs(double(rc.back.x) * fwd[0] + double(rc.back.y) * fwd[1] + double(rc.back.z) * fwd[2]);
            double dr = fabs(double(rc.right.x) * right[0] + double(rc.right.y) * right[1] + double(rc.right.z) * right[2]);
            sc += ((1.0 - df) + (1.0 - dr)) / 1e-6;
        }
        if (sc < bs) { bs = sc; best = &rc; }
    }
    if (best) return best;
byGamePos:
    uint64_t bseq = 0;
    for (int k = 0; k < kHist; ++k) {
        const Rec& rc = g_hist[k]; if (!rc.hf.seq) continue;
        float dx = rc.gpos.x - cam[0], dy = rc.gpos.y - cam[1], dz = rc.gpos.z - cam[2], d = dx * dx + dy * dy + dz * dz;
        if (d <= tol * tol * 0.25f && rc.hf.seq > bseq) { bseq = rc.hf.seq; best = &rc; }
    }
    return best;
}
static const Rec* FindRec(const float cam[3]) { return FindRec(cam, nullptr, nullptr); }

// The game's own camera position (before the head pose) of the frame rendered from 'cam'.
bool HeadGamePosition(const float cam[3], float gpos[3]) {
    std::lock_guard<std::mutex> lk(g_m);
    const Rec* rc = FindRec(cam); if (!rc) return false;
    gpos[0] = rc->gpos.x; gpos[1] = rc->gpos.y; gpos[2] = rc->gpos.z; return true;
}

bool HeadKnownPosition(const float cam[3], float* expX, float* expY) {
    std::lock_guard<std::mutex> lk(g_m);
    const Rec* rc = FindRec(cam); if (!rc) return false;
    const XrFovf& f = rc->hf.fov;
    float l = tanf(-f.angleLeft), r = tanf(f.angleRight), d = tanf(-f.angleDown), u = tanf(f.angleUp);
    if (expX) *expX = sqrtf(4.0f + (r - l) * (r - l)) / (l + r);
    if (expY) *expY = sqrtf(4.0f + (u - d) * (u - d)) / (u + d);
    return true;
}

// Render thread (Present): the record of the frame being presented. Holds the last match on a miss.
bool HeadTrackTakeFrame(const float* view, HeadFrame& out) {
    static HeadFrame last{}; static bool haveLast = false;
    if (HeadTrackFindFrame(view, out)) { last = out; haveLast = true; s_matched++; return true; }
    if (haveLast) { out = last; s_fallback++; return true; }
    s_missing++;
    return false;
}

void HeadTrackReport(char* buf, size_t size) {
    snprintf(buf, size, "head: applied %llu (no pose %llu), projection set %llu, frames matched %llu, held %llu, missing %llu, cam (%.2f %.2f %.2f)",
             (unsigned long long)s_applied.exchange(0), (unsigned long long)s_noPose.exchange(0), (unsigned long long)s_projSet.exchange(0),
             (unsigned long long)s_matched.exchange(0), (unsigned long long)s_fallback.exchange(0), (unsigned long long)s_missing.exchange(0),
             s_lastPos[0], s_lastPos[1], s_lastPos[2]);
    { size_t l = strlen(buf); uint64_t n = s_lagN.exchange(0), sum = s_lagSum.exchange(0), mx = s_lagMax.exchange(0);
      if (l + 80 < size) snprintf(buf + l, size - l, ", record lag avg %.2f max %llu frames", n ? double(sum) / double(n) : 0.0, (unsigned long long)mx); }
    { size_t l = strlen(buf); uint64_t n = s_mN.exchange(0); double d = n ? double(n) : 1.0;
      if (n && l + 200 < size) snprintf(buf + l, size - l, " | pose match: error %.3g, next best record %.3g; newest record %llu times, an older one %llu, out of order %llu",
                                        s_mBest / d, s_mNext / d, (unsigned long long)s_mAhead.exchange(0), (unsigned long long)s_mBehind.exchange(0), (unsigned long long)s_mOrder.exchange(0));
      s_mBest = s_mNext = 0; }
}
} // namespace so6vr
