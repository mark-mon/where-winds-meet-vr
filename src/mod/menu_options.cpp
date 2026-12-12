#include <atomic>
// In-headset settings menu (vrkit) for the SO6 VR mod: registers config.txt settings with the menu and
// hands the menu texture to the XR thread. Open with L3+R3 (hold) or Insert.
#include "temporal.h"
#include "menu_options.h"
#include "vrkit_record.h"
#include "vrkit_menu_core.h"
#include "menu_look.h"
#include <mutex>
#include <atomic>
namespace vrkit { namespace record { void RegisterMenuPage(const char* page, const wchar_t* logFolder, void (*beforeQuit)(), void (*extraRows)(const char* page)); } }
#include "config.h"
#include "log.h"
#include "render_res.h"
#include "head_tracking.h"
#include "xr_runtime.h"
#include "vrkit_options.h"
#include "vrkit_menu.h"
#include <windows.h>
#include <string>
#include <cstdio>

#define SO6VR_MENU_TITLE "Where Winds Meet VR"

#include "mod_paths.h"
namespace fovdlss { extern int g_camMv; }
namespace so6vr {
extern int g_aerSeamless, g_dlssPerEye, g_aerDebug, g_grassFix, g_frameCap, g_worldMarks;   // fast_aer.cpp, dx12_probe.cpp
int HagsState();   // hags.cpp: 1 on, 0 off, -1 unknown
bool D12WrapActive();   // dx12_bridge.cpp: the game draws off-screen behind a wrapper and the mod follows it
extern std::atomic<bool> g_aimHeld;   // wwm_head.cpp

// Things that wait on the desktop where the headset does not show them. The game's login is a window of NetEase's
// account SDK (class MPAY_...), not part of the game's picture: with the headset on, nothing seemed to happen after
// "Enter game". While such a window is open the panel shows a notice. Message boxes of the game's process (the
// NVIDIA driver box, "Download Notification") get one too. Only class names and visibility are read: nothing here
// sends a message to another thread's window (GetWindowText did that once and deadlocked, see FINDINGS).
namespace {
struct DeskScan { int login = 0, box = 0; wchar_t cls[64] = L""; DWORD pid = 0; };
BOOL CALLBACK DeskEnum(HWND w, LPARAM lp) {
    DeskScan& s = *(DeskScan*)lp;
    if (!IsWindowVisible(w)) return TRUE;
    wchar_t c[64] = L""; if (!GetClassNameW(w, c, 64)) return TRUE;
    DWORD pid = 0; GetWindowThreadProcessId(w, &pid);
    if (_wcsnicmp(c, L"MPAY", 4) == 0) { s.login++; wcscpy_s(s.cls, c); s.pid = pid; }
    else if (pid == GetCurrentProcessId() && wcscmp(c, L"#32770") == 0) { s.box++; if (!s.login) { wcscpy_s(s.cls, c); s.pid = pid; } }
    return TRUE;
}
void DesktopNoticeTick() {
    static int n = 0; static int state = 0;
    if (++n % 20) return;
    DeskScan s; EnumWindows(DeskEnum, (LPARAM)&s);
    const int now = s.login ? 1 : s.box ? 2 : 0;
    if (now == state) return;
    state = now;
    if (now == 1) vrkit::menu::core::SetNotice("Log in on the desktop\nThe game's login window is open on your monitor.\nIt is not visible in the headset.\nSteamVR dashboard > Desktop shows it without taking the headset off.");
    else if (now == 2) vrkit::menu::core::SetNotice("A message on the desktop is waiting\nThe game has opened a message box on your monitor.\nIt is not visible in the headset.");
    else vrkit::menu::core::SetNotice(nullptr);
    if (now) LOGI("notice: %s (window class %ls, process %lu%s)", now == 1 ? "login window on the desktop" : "message box on the desktop", s.cls, (unsigned long)s.pid, s.pid == GetCurrentProcessId() ? " = the game" : "");
    else LOGI("notice: the desktop window is gone");
}
}
bool D12Active();
int g_menuShots = 0;   // 1 = requested, 2 = running (Debug page: pictures of all menu pages)
extern int g_camPosField, g_fixCamPos, g_patchPos, g_stereoGroups, g_histSwap, g_relPure, g_skipShadow, g_patchEarly, g_afr;
extern float g_stereoUnits, g_cullMargin;
extern int g_matchAspect;
extern int g_winFill, g_flatRestore, g_afrEyes, g_loadDetectInPlay, g_d12Snap, g_snapInc, g_snapThreads;   // render_res.cpp, wwm_head.cpp (0.10.52)
extern int g_loadKeep, g_loadExitN; extern float g_loadExitCover; extern int g_xrNewOnly, g_loadStartFlat, g_loadAsScreen, g_loadHoldOn, g_loadBand; extern int g_win3d, g_winLean, g_winGameView, g_winInEyes, g_screenInEyes; extern float g_winDist, g_winWidth, g_winRes;   // wwm_head.cpp, xr_runtime.cpp
extern int g_d12History; extern int g_camLockFlat; extern int g_flatCombo;
extern std::atomic<bool> g_dumpKey;
void WwmHudConfigure();
extern const unsigned char g_fontAlegreyaRegular[], g_fontAlegreyaItalic[], g_fontAlegreyaMedium[];
extern const int g_fontAlegreyaRegularSize, g_fontAlegreyaItalicSize, g_fontAlegreyaMediumSize;
int g_menuSkin = 1;   // config MenuSkin: 1 = the game's look, 0 = plain

void DumpEyeBmp(ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, const wchar_t* path, bool alpha);
namespace {

bool g_inited = false, g_failed = false;
std::wstring g_cfgPath;

// String mirrors for settings the config stores as numbers.
std::string g_presetStr, g_fovStr, g_fovStrength, g_modeStr, g_resStr, g_reprojStr, g_anchorStr;

const char* ModeStr(int m) { return m == Config::Flat ? "Flat" : m == Config::Mono ? "Mono" : m == Config::AER ? "AER" : "Native"; }

void LogFn(const char* m) { LOGI("%s", m); }

// Frame rate for the status line (measured between Update calls = presented frames).
double g_fps = 0;
LARGE_INTEGER g_last{}, g_qpf{};
int g_frames = 0;

std::string g_actualText = "-";
std::string Status() {
    // first chip: the 3D mode
    const std::string mode0 = g_modeStr == "Flat" ? "Flat screen" : g_modeStr == "Native" ? "Native 3D" : g_modeStr == "AFR" ? "Alternate eye" :
                             g_modeStr == "FastAER" ? "Stereo rebuild" : g_modeStr;
    std::string mode = mode0; if (g_win3d && g_modeStr != "Flat") mode += " on screen";
    uint32_t w = 0, h = 0;
    RenderResCurrent(w, h);
    char b[192];
    int aw = 0, ah = 0, gw = 0, gh = 0;
    bool lim = RenderResLimited(aw, ah, gw, gh);
    if (gw > 0) snprintf(b, sizeof(b), "%s | %.0f fps | %dx%d per eye%s", mode.c_str(), g_fps, gw, gh, lim ? " (game limit)" : "");
    else snprintf(b, sizeof(b), "%s | %.0f fps | %ux%u per eye", mode.c_str(), g_fps, w, h);
    std::string rec = vrkit::record::StatusText();
    return rec.empty() ? std::string(b) : std::string(b) + " | " + rec;
}

// ---- The big 3D screen (from the wwmvr_hags / jj4 builds; Lean to look around on by default, JJ 2026-12-05)
bool s_win3d = false, s_winLean = true, s_winGameView = true;
void RegisterScreen(vrkit::Options& o) {
    s_win3d = g_win3d != 0; s_winLean = g_winLean != 0;
    o.AddBool("View", "Window3D", "Play on a big 3D screen", &s_win3d,
        "The game in 3D on a screen in the room, like a 3D TV. Much faster than the full view:\nonly the screen is drawn. Head turns never move the camera. Works with native stereo,\nalternate eye and Stereo rebuild.",
        [] { g_win3d = s_win3d ? 1 : 0; LOGI("menu: big 3D screen -> %d", g_win3d); }).visible = [] { return g_config.renderMode == Config::Native; };
    o.AddFloat("View", "Window3DDistance", "  screen distance (m)", &g_winDist, 0.8f, 8.0f, 0.1f, 1, "How far away the screen stands.")
        .visible = [] { return g_win3d != 0; };
    o.AddFloat("View", "Window3DWidth", "  screen width (m)", &g_winWidth, 0.8f, 10.0f, 0.1f, 1, "Width of the screen; its height is 9/16 of it.")
        .visible = [] { return g_win3d != 0; };
    o.AddBool("View", "Window3DLean", "  Lean to look around", &s_winLean,
        "On: leaning in or to the side looks around the screen like a window. Head turns\nnever move the camera. Off: a fixed seat.",
        [] { g_winLean = s_winLean ? 1 : 0; LOGI("menu: 3D screen lean -> %d", g_winLean); }).visible = [] { return g_win3d != 0; };
    o.AddFloat("View", "Window3DResolution", "  screen sharpness", &g_winRes, 0.0f, 3.0f, 0.1f, 1,
        "How many pixels the game draws for the screen. Higher = sharper, slower.\n0 = the full headset size (slowest).")
        .visible = [] { return g_win3d != 0; };
    s_winGameView = g_winGameView != 0;
    o.AddBool("View", "Window3DGameView", "  Game's own field of view", &s_winGameView,
        "On: the screen shows the game's own field of view, like on a monitor.\nOff: the screen's real size in the room decides it.",
        [] { g_winGameView = s_winGameView ? 1 : 0; LOGI("menu: 3D screen game view -> %d", g_winGameView); }).visible = [] { return g_win3d != 0; };
}

// Panel layout (JJ 2026-12-06, ported onto 0.10.51 on 2026-12-12): pages View / Picture / HUD / Aiming / Menu panel /
// Tests (only when asked) / Report a problem, plain labels, the look in menu_look.h.
void Register() {
    auto& o = vrkit::Options::Get();
    Config& c = g_config;

    // The menu offers Flat, Native, Stereo Rebuild and AFR. Mono (not release quality) still works when set by hand in
    // config.txt; it is then listed too, so opening the menu does not silently change the mode.
    g_modeStr = ModeStr(c.renderMode == Config::AER ? Config::Mono : c.renderMode);
    if (g_modeStr == "Native" && g_afr) g_modeStr = g_afr == 2 ? "FastAER" : "AFR";
    // (MODES6 tried and withdrawn the same evening, JJ: the 3D window works with every stereo mode, so it stays a switch;
    // Mono is hidden in the author's 0.10.51, so it stays hidden here too)
    const bool showMono = g_modeStr == "Mono";
    std::vector<std::string> modes = showMono ? std::vector<std::string>{"Flat", "Mono", "Native", "FastAER", "AFR"} : std::vector<std::string>{"Flat", "Native", "FastAER", "AFR"};
    auto& mode = o.AddChoice("View", "RenderMode", "How the game is shown", &g_modeStr, modes,
        "Flat screen: the game on a big screen in front of you. Native stereo: real 3D, both eyes drawn every frame. Stereo rebuild: one eye drawn per frame, the other rebuilt from it - much faster, but may show some flaws. Alternate eye: one eye per frame, the other keeps its last picture.",
        [] {
            int m = g_modeStr == "Flat" ? Config::Flat : g_modeStr == "Mono" ? Config::Mono : Config::Native;
            g_afr = g_modeStr == "AFR" ? 1 : g_modeStr == "FastAER" ? 2 : 0;
            g_config.renderMode = m;
            g_config.activeMode = m;
            LOGI("menu: render mode -> %s", g_modeStr.c_str());
        });
    mode.choiceLabels = showMono ? std::vector<std::string>{"Flat screen", "Mono (head-tracked)", "Native stereo", "Stereo rebuild", "Alternate eye (AFR)"}
                                 : std::vector<std::string>{"Flat screen", "Native stereo", "Stereo rebuild", "Alternate eye (AFR)"};
    RegisterScreen(o);

    o.AddFloat("View", "WorldScale", "Your size in the world", &c.worldScale, 0.05f, 10.0f, 0.05f, 2,
        "1 = your real size. Higher values make you a giant: the world looks smaller, and depth and head movement are exaggerated.");
    o.AddBool("View", "HorizonLock", "Keep the horizon level", &c.horizonLock,
        "The game camera no longer tilts up and down; you look up and down with your head.");
    g_reprojStr = c.reprojection == 1 ? "Mod" : "Runtime";
    // Render size: the game's window or the headset's own size (render_res.cpp). Live.
    g_resStr = c.renderResMode == Config::ResGame ? "Game" : c.renderResMode == Config::ResAuto ? "Auto" : "Custom";
    {
        std::vector<std::string> vals = {"Game", "Auto"}, labels = {"Game window", "Headset"};
        if (c.renderResMode == Config::ResExplicit) { vals.push_back("Custom"); labels.push_back("Custom (config.txt)"); }
        auto& rr = o.AddChoice("Picture", "RenderResolutionMode", "Resolution", &g_resStr, vals,
            "Size each eye is rendered at.\nGame window: the size of the game's window (as before).\n"
            "Headset: the headset's own recommended size, whatever the monitor is - sharper, slower.",
            [] { auto& c = g_config; if (g_resStr == "Game") c.renderResMode = Config::ResGame; else if (g_resStr == "Auto") c.renderResMode = Config::ResAuto;
                 LOGI("menu: render resolution -> %s", g_resStr.c_str()); });
        rr.choiceLabels = labels;
    }
    o.AddFloat("Picture", "RenderScale", "Resolution scale", &c.renderScale, 0.3f, 3.0f, 0.05f, 2,
        "Multiplies the Headset size. 1.0 = what the headset recommends. Lower it for more frames\nper second; it changes a moment after you stop. The game never renders wider than its own\nresolution setting: the line at the bottom says what it really renders.")
        .visible = [] { return g_config.renderResMode != Config::ResGame; };
    {   // read-only row: what the game really renders (the game caps the width at its own resolution setting)
        auto& ar = o.AddChoice("Picture", "", "Rendered now", &g_actualText, {""},
            "What the game really renders per eye. It never renders wider than the width of its own\nresolution setting: \"game limit\" means the scale asks for more than that. Raise the game's\nresolution (NVIDIA DSR / AMD VSR give sizes above the monitor's) or lower the scale.");
        ar.visible = [] { return g_config.renderResMode != Config::ResGame; };
    }
    o.AddFloat("Picture", "LumaSharpen", "Sharpness", &c.sharpen, 0.0f, 10.0f, 0.05f, 2,
        "Sharpens the headset picture (not the HUD). 0 = off, 0.65 = the usual setting, up to 10. Changes at once - use it to tell softness from other problems.");
    // DX12: foveation. Both work in native stereo and alternate eye; they add up.
    {
        o.AddBool("Picture", "FoveatedDlss", "Foveated DLSS (faster)", &c.fovDlss,
            "DLSS only works on the centre of each eye; the edge is upscaled with a cheap\nfilter. Saves a large part of DLSS's cost at big render sizes. Needs DLSS on in the\ngame. DirectX 12 only.",
            [] { LOGI("menu: foveated DLSS -> %d", (int)g_config.fovDlss); })
            .visible = [] { return D12Active(); };
        o.AddFloat("Picture", "FoveatedDlssSize", "  size of the sharp centre", &c.fovDlssSize, 0.30f, 1.00f, 0.05f, 2,
            "Size of the part DLSS still does, as a fraction of the eye picture's width and height.\nSmaller = faster, and the soft edge comes closer to where you look.")
            .visible = [] { return D12Active() && g_config.fovDlss; };
        o.AddBool("Picture", "FoveatedDlssBorder", "  show its border", &c.fovDlssBorder, "Draw a red frame around the sharp centre (for setting it up).")
            .visible = [] { return D12Active() && g_config.fovDlss; };
        g_presetStr = c.dlssPreset > 0 && c.dlssPreset < 27 ? std::string(1, char('A' + c.dlssPreset - 1)) : "Game";
        o.AddChoice("Picture", "DlssPreset", "DLSS model", &g_presetStr, {"Game", "E", "F", "J", "K", "L", "M"},
            "Which DLSS model the game's DLSS runs, whatever quality mode is set in the game.\nGame = the game's own choice (Quality -> K). E / F: older models. J / K: first\ntransformer models. L / M: newest (DLSS 4.5; M for Performance, L for Ultra\nPerformance by NVIDIA's own table). Needs a DLSS library that has the preset.\nWith foveated DLSS on it applies at once; otherwise when the game next sets DLSS\nup: change the DLSS quality in the game's menu once, or restart.",
            [] { g_config.dlssPreset = g_presetStr.size() == 1 ? g_presetStr[0] - 'A' + 1 : 0; LOGI("menu: DLSS preset -> %s (%d)", g_presetStr.c_str(), g_config.dlssPreset); })
            .visible = [] { return D12Active(); };
        g_fovStr = c.fovRender == 1 ? "Mild" : c.fovRender == 2 ? "Medium" : c.fovRender == 3 ? "Strong" : "Off";
        o.AddChoice("Picture", "FoveatedRendering", "Less detail at the edges", &g_fovStr, {"Off", "Mild", "Medium", "Strong"},
            "The edge of each eye is shaded with fewer pixels (variable rate shading).\nMild: half detail in the outer part only. Medium: half detail everywhere outside\nthe centre. Strong: as Medium, quarter detail at the very edge. DirectX 12 only.",
            [] { g_config.fovRender = g_fovStr == "Mild" ? 1 : g_fovStr == "Medium" ? 2 : g_fovStr == "Strong" ? 3 : 0; LOGI("menu: foveated rendering -> %s", g_fovStr.c_str()); })
            .visible = [] { return D12Active(); };
        o.AddFloat("Picture", "FoveatedRenderingCentre", "  size of the full-detail centre", &c.fovRenderInner, 0.20f, 0.90f, 0.05f, 2,
            "How far from the middle of the eye picture full detail goes (0.5 = half way to the edge).")
            .visible = [] { return D12Active() && g_config.fovRender > 0; };
    }
    auto& rp = o.AddChoice("View", "Reprojection", "Head-motion correction", &g_reprojStr, {"Mod", "Runtime"},
        "Who moves each finished picture to where your head is when it is shown, so the view stays steady. Mod is recommended.",
        [] { g_config.reprojection = g_reprojStr == "Mod" ? 1 : 0; });
    rp.choiceLabels = {"Mod (recommended)", "SteamVR / driver"};
    o.AddFloat("View", "PredictionFrames", "Head look-ahead (frames)", &c.predictionFrames, 0.0f, 5.0f, 0.25f, 2,
        "How far ahead the mod guesses where your head will be, in headset frames. Lower it if the view lags behind your head, raise it if it overshoots.");
    o.AddAction("View", "Re-centre (F9)", [] { HeadTrackRequestRecenter(); }, "Makes where you are and where you look now the centre of the view.");

    // HUD
    o.AddBool("HUD", "HudLayer", "HUD on its own panel", &c.hudLayer,
        "Show the game's HUD on a flat panel instead of inside the 3D image.\nApplies from the next frame.",
        [] { WwmHudConfigure(); });
    o.AddFloat("HUD", "HudDistance", "HUD distance (m)", &c.hudDistance, 0.3f, 10.0f, 0.05f, 2, "How far away the HUD panel is.");
    o.AddFloat("HUD", "HudWidth", "HUD width (m)", &c.hudWidth, 0.2f, 10.0f, 0.05f, 2, "Width of the HUD panel; its height follows the HUD's shape.");
    o.AddFloat("HUD", "HudOffsetY", "HUD height (m)", &c.hudOffsetY, -2.0f, 2.0f, 0.01f, 2, "Up (+) or down (-) from eye level.");
    {   static std::string wm; wm = g_worldMarks == 0 ? "On the HUD panel" : g_worldMarks == 1 ? "On the enemy, far" : "On the enemy";
        o.AddChoice("HUD", "WorldMarks", "Enemy level marks / health bars", &wm, {"On the enemy", "On the enemy, far", "On the HUD panel"},
            "On the enemy: drawn into the picture of each eye, over the enemy and at its distance.\nOn the enemy, far: the same, but at a far distance for both eyes.\nOn the HUD panel: as before 0.10.49 (they slide when you turn your head).",
            [] { g_worldMarks = wm == "On the HUD panel" ? 0 : wm == "On the enemy, far" ? 1 : 2; LOGI("menu: enemy marks -> %s (WorldMarks %d)", wm.c_str(), g_worldMarks); }); }
    o.AddBool("Aiming", "AimHud", "Far HUD while aiming (LT + RT)", &c.aimHud,
        "While LT and RT are held together (bow aim) the HUD panel moves out to the\ndistance below and grows with it, so it looks the same size: the crosshair\nthen sits at the target's depth instead of doubling in front of it.");
    o.AddFloat("Aiming", "AimHudDistance", "  its distance (m)", &c.aimHudDistance, 1.0f, 50.0f, 0.5f, 1, "How far away the HUD panel is while aiming.");
    {   static std::string aimWith; aimWith = c.aimWith == 1 ? "Head" : "Right stick";
        o.AddChoice("Aiming", "AimWith", "Aim with", &aimWith, {"Right stick", "Head"},
            "Right stick: the game's own aiming.\nHead: while LT and RT are held the arrow goes where you look. The view stays\nwith your head, the mod steers the game's camera there with the right stick\nthe game reads, and your own right stick turns the view. The crosshair shows\nwhere the camera really points.",
            [] { g_config.aimWith = aimWith == "Head" ? 1 : 0; LOGI("menu: aim with -> %s", aimWith.c_str()); }); }
    {   static std::string steer; steer = c.aimSteer == 1 ? "Right stick" : "Mouse";
        o.AddChoice("Aiming", "AimSteer", "  head aim turns the camera by", &steer, {"Right stick", "Mouse"},
            "How the mod turns the game's camera to where you look.\nRight stick: for playing with a gamepad. Set the game's controller\nsensitivity to maximum so the camera can keep up with your head.\nMouse: only for playing with keyboard and mouse. With a gamepad the game\nputs the bow away as soon as it sees mouse movement.",
            [] { g_config.aimSteer = steer == "Right stick" ? 1 : 0; LOGI("menu: head aim steering -> %s", steer.c_str()); }); }
    g_anchorStr = c.hudAnchor == 1 ? "Head" : "World";
    auto& an = o.AddChoice("HUD", "HudAnchor", "HUD placement", &g_anchorStr, {"World", "Head"},
        "World: fixed in front of you (Recentre moves it). Head: follows your head.",
        [] { g_config.hudAnchor = g_anchorStr == "Head" ? 1 : 0; });
    an.choiceLabels = {"World (fixed)", "Head (follows)"};
    o.AddBool("HUD", "HudOnDesktop", "HUD on the monitor", &c.hudOnDesktop, "Also draw the HUD over the image on the monitor.");
    o.AddAction("HUD", "Show / hide the HUD panel (F10)", [] { XrToggleHud(); }, "Hides the HUD panel, or shows it again.");

    // Menu panel itself
    vrkit::menu::AddPlacementOptions(o, c.menu, "Menu panel");

    // Test switches: live, NOT saved (every start begins with the config.txt values)
    const char* T = "Tests (only when asked)";
    static bool dFix, dPos, dGroups, dHist;
    dFix = g_fixCamPos != 0; dPos = g_patchPos != 0; dGroups = g_stereoGroups != 0; dHist = g_histSwap != 0;
    static bool dField; dField = g_camPosField != 0;
    o.AddBool(T, "", "Head position in the game camera", &dField,
        "CameraPositionField. The game's camera object gets the head-tracked position,\nso everything it draws follows head movement. Off = 0.9.12 behaviour.",
        [] { g_camPosField = dField ? 1 : 0; LOGI("menu: CameraPositionField -> %d", g_camPosField); });
    o.AddBool(T, "", "Camera position fix", &dFix,
        "FixCameraPosition. The game's camera-position constant follows the head\n(lighting and shadows). Off = 0.9.8 behaviour.",
        [] { g_fixCamPos = dFix ? 1 : 0; LOGI("menu: FixCameraPosition -> %d", g_fixCamPos); });
    o.AddBool(T, "", "Right eye: own camera position", &dPos,
        "StereoPatchPosition. The right eye's camera position / camera matrices are\nmoved by the eye distance. Off = it keeps the left eye's.",
        [] { g_patchPos = dPos ? 1 : 0; LOGI("menu: StereoPatchPosition -> %d", g_patchPos); });
    static bool dAsp; dAsp = g_matchAspect != 0;
    o.AddBool(T, "", "Picture shape = headset view", &dAsp,
        "MatchWindowAspect. Resizes the game window so the picture has the shape of\nthe headset's view. Off = shadows slide when the head turns.",
        [] { g_matchAspect = dAsp ? 1 : 0; LOGI("menu: MatchWindowAspect -> %d", g_matchAspect); });
    static bool dRel; dRel = g_relPure != 0;
    o.AddBool(T, "", "Right eye: no shift of camera-relative rows", &dRel,
        "StereoRelRowsPure. On = grass / ground cover get their eye offset from the\ncamera position only. Off = 0.9.11 behaviour (moved twice, floats).",
        [] { g_relPure = dRel ? 1 : 0; LOGI("menu: StereoRelRowsPure -> %d", g_relPure); });
    o.AddBool(T, "", "Right eye: per-object matrices", &dGroups,
        "StereoPatchGroups. Off = only objects drawn with the per-view rows move\nin the right eye (most of the scene loses its depth).",
        [] { g_stereoGroups = dGroups ? 1 : 0; LOGI("menu: StereoPatchGroups -> %d", g_stereoGroups); });
    o.AddBool(T, "", "Per-eye temporal history", &dHist,
        "StereoHistory. Each eye keeps its own copies of the textures the game\ncarries from frame to frame.",
        [] { g_histSwap = dHist ? 1 : 0; LOGI("menu: StereoHistory -> %d", g_histSwap); });
    static bool dShadow; dShadow = g_skipShadow != 0;
    o.AddBool(T, "", "Right eye: reuse the shadow maps", &dShadow,
        "StereoSkipShadowLists. The shadow maps are the same for both eyes: do not draw\nthem a second time. Saves GPU time. Off = drawn again for the right eye.",
        [] { g_skipShadow = dShadow ? 1 : 0; LOGI("menu: StereoSkipShadowLists -> %d", g_skipShadow); });
    static bool dCamLock; dCamLock = g_camLockFlat != 0;
    o.AddBool("View", "CameraLockedFlat", "Flat screen for close-ups", &dCamLock,
        "The character creator films the character with a camera of its own through a long\nlens. In 3D that picture would hang in front of your face and ignore your head.\nOn: the mod notices that another camera than the world's draws the scene and\nshows it on the flat screen for as long as that lasts. Off: always 3D.",
        [] { g_camLockFlat = dCamLock ? 1 : 0; LOGI("menu: flat screen for portrait scenes -> %d", g_camLockFlat); })
        .visible = [] { return D12Active(); };
    {   static std::string combo; static const char* kCombo[4] = {"Off", "L3 + LT", "L3 + Start", "R3 + Back"};
        combo = kCombo[g_flatCombo >= 0 && g_flatCombo <= 3 ? g_flatCombo : 0];
        o.AddChoice("View", "FlatToggleCombo", "Flat / 3D switch buttons", &combo, {"Off", "L3 + LT", "L3 + Start", "R3 + Back"},
            "Hold this combo for a third of a second to switch between the flat screen\nand 3D, for screens that look wrong in 3D. Pick one you do not press by\naccident in fights, or Off.",
            [] { for (int k = 0; k < 4; ++k) if (combo == kCombo[k]) g_flatCombo = k; LOGI("menu: flat screen combo -> %s", combo.c_str()); }); }
    static bool dEyeHist; dEyeHist = g_d12History >= 2;
    o.AddBool(T, "PerEyeHistory", "Own shadow / lighting history per eye", &dEyeHist,
        "Experimental, native mode, DirectX 12. The game smooths shadows and lighting over\nseveral frames. On: each eye continues from its own last frame. Off (default): both\neyes share one. No visible difference found so far; about 1 % slower when on.",
        [] { g_d12History = dEyeHist ? 2 : 1; LOGI("menu: per-eye history -> %d", g_d12History); })
        .visible = [] { return D12Active(); };
    static bool dEarly; dEarly = g_patchEarly != 0;
    o.AddBool(T, "", "Right eye: prepare during the left eye", &dEarly,
        "StereoPatchEarly. The right eye's data is computed while the graphics card still\ndraws the left eye, not after it. Same picture, less idle time. Off = as before.",
        [] { g_patchEarly = dEarly ? 1 : 0; LOGI("menu: StereoPatchEarly -> %d", g_patchEarly); });
    o.AddFloat(T, "", "Eye separation scale", &g_stereoUnits, 0.0f, 4.0f, 0.25f, 2,
        "StereoWorldUnitsPerMetre. 1 = real. 0 = both eyes identical (no depth).");
    o.AddFloat(T, "", "Culling margin", &g_cullMargin, 0.0f, 2.0f, 0.1f, 1,
        "CullFovMargin. Keep at 1.0. Other values make grass smear towards the\ncentre of the view (0 = the game's own flat-screen culling).");
    // 0.10.4x-0.10.51 switches (the author had them on the Debug page)
    o.AddInt(T, "RightEyeMotionFix", "Native: right-eye DLSS motion fix", &fovdlss::g_camMv, 0, 4, 2,
        "Native stereo with DLSS: 4 = the right eye gets its own motion vectors (camera motion +\nthe left eye's object motion), 2 = camera motion only, 0 = the game's vectors as before.");
    o.AddInt(T, "RightEyeGrassFix", "Native: right eye reuses grass map", &g_grassFix, 0, 1, 1,
        "1 = the right eye reuses the left eye's grass bending map (grass round the character is\nnot bent twice). 0 = off, as before.");
    o.AddInt(T, "FrameCap", "Rebuild / alternate eye: cap game to headset rate", &g_frameCap, 0, 1, 1,
        "1 = the game is held to the headset's refresh rate in these modes, so the GPU keeps room\nfor the headset's own frames (smoother; fpsVR shows the full rate). 0 = the game runs free.");
    o.AddInt(T, "DlssPerEye", "Rebuild / alternate eye: DLSS history per eye", &g_dlssPerEye, 0, 1, 1,
        "1 = each eye has its own DLSS instance and its motion vectors point into that eye's own\nlast frame. 0 = one shared instance with the game's vectors, to compare.");
    o.AddInt(T, "FastAerSeamless", "Stereo rebuild: seamless infill edges", &g_aerSeamless, 0, 1, 1,
        "1 = the seamless-edges pass (thin objects are not doubled, no outline where the rebuilt\narea meets the real picture). 0 = off, to compare.");
    o.AddInt(T, "FastAerDebug", "Stereo rebuild: show rebuilt areas", &g_aerDebug, 0, 2, 1,
        "1 = tint what was filled in: blue = from the eye's own last frame, orange = background\nmirrored in, green / yellow = seam pixels, red = nothing found. 2 = distance map.");

    o.AddInt(T, "D12Snapshot", "Native stereo: copy constants at submit", &g_d12Snap, 0, 1, 1,
        "1 = the right eye's constants are copied when the game submits its work (safe from reuse, costs render-thread time).\n0 = they are read at Present on several threads (faster; the game may already be reusing that memory).");
    o.AddInt(T, "D12SnapIncremental", "  copy only the newly used part", &g_snapInc, 0, 1, 1,
        "1 = when a buffer is used again later in the frame, only the part from the new use onwards is copied again.\n0 = the whole buffer is copied again (as before). Test: watch for single-frame flashes in the right eye.");
    o.AddInt(T, "D12SnapThreads", "  copy on this many threads", &g_snapThreads, 0, 8, 1,
        "0 or 1 = the render thread copies alone (as before). 2-8 = the copies are split over that many threads.");
    o.AddInt(T, "XrNewFramesOnly", "Send only new frames to the headset", &g_xrNewOnly, 0, 1, 1,
        "1 = a frame goes to the headset only when the game has drawn a new one: the Virtual Desktop\noverlay shows the game's real frame rate. 0 = every headset refresh (the overlay shows ~90).");
    o.AddInt(T, "LoadingAsScreen", "Loading screens on a 16:9 screen", &g_loadAsScreen, 0, 1, 1,
        "1 = loading pictures are shown on a flat 16:9 screen in the room, black around it. 0 = as the game draws them.");
    o.AddInt(T, "LoadingDetectInPlay", "  also detect loading screens during play", &g_loadDetectInPlay, 0, 1, 1,
        "1 = the loading flow stays on all session: a picture mostly covered by UI is taken for a loading screen (menus such\nas the map set it off too). 0 = only the game's first load; after it the loading flow is off (recommended).");
    o.AddInt(T, "LoadingStartFlat", "  3D starts on the 16:9 screen until gameplay", &g_loadStartFlat, 0, 1, 1,
        "1 = when 3D starts (also in the middle of a load) the picture stays on the 16:9 screen until the\nloading screen is gone. 0 = 3D at once (the loading picture can pop into a square for a moment).");
    o.AddInt(T, "LoadingBand", "  square loading picture: 16:9 middle only", &g_loadBand, 0, 2, 1,
        "2 = any square flat picture (loads, the moment 3D starts) shows only its 16:9 middle.\n1 = loading screens only. 0 = the whole square.");
    o.AddInt(T, "LoadingExitReadings", "  readings before leaving the load", &g_loadExitN, 1, 30, 1,
        "How many pictures in a row must show the world (little loading UI) before 3D comes back.\nLower = quicker into the world, higher = safer against a flicker mid-load. Was 10.");
    o.AddFloat(T, "LoadingExitCover", "  loading UI below this = world", &g_loadExitCover, 0.05f, 0.84f, 0.05f, 2,
        "How little of the picture the loading UI may still cover to count as the world. Was 0.50.");
    o.AddInt(T, "LoadingKeepWindow", "  window stays 16:9 until the load is over", &g_loadKeep, 0, 1, 1,
        "1 = when 3D starts, the game window keeps its 16:9 shape until the loading screen is gone,\nthen a moment on the flat screen while it changes shape. 0 = the window changes shape at once.");
    o.AddInt(T, "LoadingHoldWindow", "  keep the window 16:9 during loads (risky)", &g_loadHoldOn, 0, 1, 1,
        "1 = the game window keeps its 16:9 shape while a loading screen is up, so the loading picture is not zoomed.\nTwo earlier tests froze the game with this on.");
    o.AddInt(T, "ScreenInEyes", "Menus / title: screen drawn into the eyes", &g_screenInEyes, 0, 1, 1,
        "1 = the title and menu screen is drawn into each eye's full picture (Virtual Desktop fix).\n0 = a separate screen layer, as before.");
    o.AddInt(T, "Window3DInEyes", "3D screen drawn into the eyes", &g_winInEyes, 0, 1, 1,
        "1 = the big 3D screen is drawn into each eye's full picture. 0 = per-eye screen layers.");
    o.AddInt(T, "WindowFillScreen", "Reshaped window fills the monitor", &g_winFill, 0, 1, 1,
        "1 = when the mod changes the game window's shape, it makes it as large as the monitor allows\n(and moves it back onto the monitor). 0 = one side is shrunk, as before. Always on with the 3D screen.");
    o.AddInt(T, "FlatWindowRestore", "Flat mode: window back to 16:9", &g_flatRestore, 0, 1, 1,
        "1 = switching to Flat puts the game window back to 16:9 and the game's own size.\n0 = the window keeps the shape it had, as before.");
    o.AddInt(T, "AfrEyesWithoutReplay", "Alternate eye / Stereo Rebuild without StereoReplay", &g_afrEyes, 0, 1, 1,
        "1 = AFR and Stereo Rebuild pose the camera per eye without \"StereoReplay = 1\" in config.txt (default).\n0 = as in 0.10.51 (without that line they fall back to the flat screen).");

    // Report a problem (last page): record what the headset shows, with full logging, for a problem report
    static std::wstring modDir = ModDir();
    vrkit::record::RegisterMenuPage("Report a problem", modDir.c_str(), [] { LOGI("menu: 'Open the log folder and quit the game' - the game is ended on purpose"); },
        [](const char* page) { vrkit::Options::Get().AddInt(page, "StatsIntervalSec", "Log statistics every (s)", &g_config.statsIntervalSec, 0, 120, 5,
                "Seconds between performance lines in wwmvr.log (0 = off).");
            vrkit::Options::Get().AddAction(page, "Save eye pictures (F11)", [] { g_dumpKey = true; LOGI("menu: dump requested"); },
            "Writes both eye images and the HUD image into the mod folder\n(dumpNN_*.bmp). Use it while the picture is wrong.");
            vrkit::Options::Get().AddAction(page, "Save pictures of this panel", [] { g_menuShots = 1; LOGI("menu: pictures of all pages requested"); },
            "Writes one picture per page of this panel, with the current settings, and\na copy of config.txt into recordings\\menus_<time> in the mod folder."); });
}

} // namespace

// ---------------------------------------------------------------------------------------------------------
// Debug capture (vrkit::record::Capture): the video is for reproducing a problem, so while it records the log
// runs at full detail, and afterwards the capture folder also gets the log of exactly that time, both eye
// pictures + the HUD picture, and one frame of all shader constants. Then the panel opens again.
// ---------------------------------------------------------------------------------------------------------
std::atomic<bool> g_captureLog{false};       // one log line per presented frame (d3d_hooks.cpp)
extern std::wstring g_dumpDir; extern std::atomic<int> g_ringsReq; extern HWND g_gameWnd; extern const char* g_modVersion;
void XrDescribe(char* buf, size_t size);
void StereoReport(char* buf, size_t size); void HeadTrackReport(char* buf, size_t size);
namespace {
std::mutex g_capM; std::wstring g_capDir;
std::atomic<int> g_capState{0};               // 0 idle, 1 video done (render thread: start the dumps), 2 dumps running
long g_capLogFrom = -1; bool g_capSavedVerbose = false; int g_capSavedStats = 10; bool g_capRaised = false;
int g_capFrames = 0;

void CaptureLogSettings(const char* what) {
    char hs[512]; XrDescribe(hs, sizeof hs);
    uint32_t w = 0, h = 0; RenderResCurrent(w, h);
    RECT rc{}; if (g_gameWnd) GetClientRect(g_gameWnd, &rc);
    LOGI("capture %s: %s %s | %s | per eye %ux%u | game window %ldx%ld", what, SO6VR_MENU_TITLE, g_modVersion, hs, w, h, rc.right, rc.bottom);
    LOGI("capture %s: mode %d, HUD layer %d (distance %.2f width %.2f offset %.2f anchor %d), prediction %.2f frames, reprojection %d",
         what, (int)g_config.activeMode, (int)g_config.hudLayer, g_config.hudDistance, g_config.hudWidth, g_config.hudOffsetY,
         g_config.hudAnchor, g_config.predictionFrames, g_config.reprojection);
    LOGI("capture %s: live switches: CameraPositionField %d, FixCameraPosition %d, StereoPatchPosition %d, StereoPatchGroups %d, "
         "StereoHistory %d, StereoRelRowsPure %d, MatchWindowAspect %d, CullFovMargin %.2f, eye separation scale %.2f",
         what, g_camPosField, g_fixCamPos, g_patchPos, g_stereoGroups, g_histSwap, g_relPure, g_matchAspect, g_cullMargin, g_stereoUnits);
}
} // namespace

void DumpBlackBox(const char* why);   // d3d_hooks.cpp
std::string UpscalerModules();          // wwm_stereo.cpp
// Recorder's control thread. Only flags and logging here; everything touching D3D happens in MenuOnPresent.
void CaptureHook(int phase, const wchar_t* folder, bool fromReplay) {
    std::lock_guard<std::mutex> lk(g_capM);
    if (phase == 0) {
        g_capLogFrom = Log::Tell();
        LOGI("======== DEBUG CAPTURE START (video being recorded; logging at full detail until it ends) ========");
        CaptureLogSettings("start");
        g_capSavedVerbose = g_config.verboseLog; g_capSavedStats = g_config.statsIntervalSec; g_capRaised = true;
        g_config.verboseLog = true;
        g_config.statsIntervalSec = 1;            // every statistics line once a second instead of every 10 s
        g_captureLog = true;                      // + one line per presented frame
        return;
    }
    if (g_capRaised) { g_captureLog = false; g_config.verboseLog = g_capSavedVerbose; g_config.statsIntervalSec = g_capSavedStats; g_capRaised = false; }
    if (fromReplay) { g_capLogFrom = -(768 * 1024); LOGI("======== DEBUG CAPTURE of the instant replay (the log is the normal one, last 768 KB) ========"); CaptureLogSettings("replay"); }
    else LOGI("======== DEBUG CAPTURE: video finished, writing pictures and constants ========");
    LOGI("capture: %s", UpscalerModules().c_str());
    DumpBlackBox(fromReplay ? "instant replay capture" : "end of the debug capture");
    g_capDir = folder ? folder : L"";
    g_capState = 1;
}

// Render thread, every presented frame.
static void CaptureOnPresent() {
    int st = g_capState.load();
    if (st == 0) return;
    std::lock_guard<std::mutex> lk(g_capM);
    if (st == 1) {
        g_dumpDir = g_capDir;
        g_dumpKey = true;                         // both eyes + HUD colour / alpha, as "dumpNN_*.bmp" in the capture folder
        g_ringsReq = 1;                           // one frame of every constant ring -> rings.bin
        g_capFrames = 0; g_capState = 2;
        return;
    }
    // st == 2: give the dumps a few frames (the constants need two), at most ~3 s when nothing is being rendered
    ++g_capFrames;
    bool ringsDone = g_ringsReq.load() != 1;
    if (g_capFrames < 6 || (!ringsDone && g_capFrames < 240)) return;
    if (!ringsDone) { g_ringsReq = 0; LOGI("capture: no frame of constants was written (no stereo frame in this time)"); }
    char buf[4096];
    StereoReport(buf, sizeof buf); LOGI("capture end: %s", buf);
    CaptureLogSettings("end");
    LOGI("======== DEBUG CAPTURE END: %ls ========", g_capDir.c_str());
    Log::CopyFrom(g_capLogFrom == -1 ? 0 : g_capLogFrom, (g_capDir + L"wwmvr_capture.log").c_str());
    CopyFileW((ModDir() + L"\\config.txt").c_str(), (g_capDir + L"config.txt").c_str(), FALSE);
    g_dumpDir.clear(); g_capLogFrom = -1;
    g_capState = 0;
    vrkit::menu::core::SetOpen(true);             // "done": the panel comes back, its status line names the folder
}

void MenuOnPresent(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (g_failed || !dev || !ctx) return;
    if (!g_inited) {
        g_inited = true;
        g_cfgPath = ModDir() + L"\\config.txt";   // the mod's own folder (was: next to the exe = the game folder)
        vrkit::SetLog(&LogFn);
        Register();
        vrkit::menu::Settings s;
        s.title = SO6VR_MENU_TITLE;
        s.configPath = g_cfgPath;
        s.statusLine = &Status;
        // the game's look: charcoal panel, ivory lettering, gold accents; Alegreya Sans is the closest open font
        s.skin = g_menuSkin;
        s.fontBody = { g_fontAlegreyaRegular, g_fontAlegreyaRegularSize };
        s.fontItalic = { g_fontAlegreyaItalic, g_fontAlegreyaItalicSize };
        s.fontTitle = { g_fontAlegreyaMedium, g_fontAlegreyaMediumSize };
        menulook::Apply(vrkit::Options::Get(), s);   // square panel, sub-headings, mode buttons (menu_look.h)
        if (!vrkit::menu::Init(dev, ctx, s)) { g_failed = true; LOGE("settings menu: init failed"); return; }
        QueryPerformanceFrequency(&g_qpf); QueryPerformanceCounter(&g_last);
        LOGI("settings menu ready (hold L3+R3 or press Insert)");
    }
    ++g_frames;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    double dt = double(now.QuadPart - g_last.QuadPart) / double(g_qpf.QuadPart);
    if (dt >= 0.5) { g_fps = g_frames / dt; g_frames = 0; g_last = now; }

    static int retry = 0;
    if (++retry % 300 == 1) vrkit::input::InstallHooks();   // the game may load XInput late
    // Gamepad: a combo held for 0.3 s = flat screen <-> the 3D mode used before (L3 + LT until 0.10.33, now a choice). For screens
    // that do not work in 3D and that nobody can send a save for (online game). Config FlatToggleCombo = false: off.
    if (g_flatCombo) {
        unsigned short b = 0; unsigned char lt = 0, rt = 0; static ULONGLONG since = 0; static bool fired = false; static int backMode = Config::Native; static int backAfr = 0;
        // which combo (panel, View page): 1 = L3 + LT, 2 = L3 + Start, 3 = R3 + Back. Never together with the other
        // stick click: L3 + R3 opens the panel.
        const bool pad = vrkit::input::LastPad(&b, &lt, &rt) && !vrkit::input::GameInputBlocked();
        const bool l3 = (b & 0x0040) != 0, r3 = (b & 0x0080) != 0, start = (b & 0x0010) != 0, back = (b & 0x0020) != 0;
        const bool down = pad && (g_flatCombo == 1 ? (l3 && !r3 && lt > 150) : g_flatCombo == 2 ? (l3 && !r3 && start) : g_flatCombo == 3 ? (r3 && !l3 && back) : false);
        if (!down) { since = 0; fired = false; }
        else if (!since) since = GetTickCount64();
        else if (!fired && GetTickCount64() - since >= 300) {
            fired = true;
            if (g_config.activeMode != Config::Flat) { backMode = g_config.activeMode; backAfr = g_afr; g_config.renderMode = g_config.activeMode = Config::Flat; g_afr = 0; }
            else { g_config.renderMode = g_config.activeMode = backMode; g_afr = backAfr; }
            g_modeStr = g_config.activeMode == Config::Flat ? "Flat" : g_afr == 2 ? "FastAER" : g_afr ? "AFR" : ModeStr(g_config.activeMode);   // (what the panel shows)
            LOGI("pad: %s -> render mode %s", g_flatCombo == 1 ? "L3 + LT" : g_flatCombo == 2 ? "L3 + Start" : "R3 + Back", g_config.activeMode == Config::Flat ? "Flat" : g_afr ? "AFR" : ModeStr(g_config.activeMode));
        }
    }
    CaptureOnPresent();
    {   int aw = 0, ah = 0, gw = 0, gh = 0; bool lim = RenderResLimited(aw, ah, gw, gh); char t[96];
        if (gw <= 0) snprintf(t, sizeof(t), "-");
        else if (lim) snprintf(t, sizeof(t), "%dx%d - game limit (asked %dx%d)", gw, gh, aw, ah);
        else if (RenderResClamped() && aw > 0 && gw < aw) snprintf(t, sizeof(t), "%dx%d, upscaled to %dx%d - LARGEST possible (8192 wide per eye)", gw, gh, aw, ah);
        else if (RenderResClamped()) snprintf(t, sizeof(t), "%dx%d - LARGEST possible (8192 wide per eye)", gw, gh);
        else if (aw > 0 && gw < aw - 8) snprintf(t, sizeof(t), "%dx%d, upscaled to %dx%d", gw, gh, aw, ah);
        else snprintf(t, sizeof(t), "%dx%d", gw, gh);
        g_actualText = t; }
    DesktopNoticeTick();
    {   // Is HAGS on? Then the first page of the panel says so in red - unless the mod follows the buffers the game draws
        // into behind the frame-generation plugin (dx12_bridge.cpp, FollowWrapperBuffers): that is the case that works.
        // The follow starts in the world (loading screens copy nothing), so the warning waits 90 s for it and goes
        // away when it starts. Looked at every 2 s.
        static int st = -2; static ULONGLONG t0 = 0, last = 0; static int shown = -1; static bool everFollowed = false;
        const ULONGLONG now = GetTickCount64(); if (!t0) t0 = now;
        if (now - t0 > 3000 && now - last >= 2000) {
            last = now; if (st == -2) st = HagsState();
            const bool follow = D12WrapActive(); if (follow) everFollowed = true;
            const bool hags = st == 1 || g_config.debugHags == 1;
            const int want = (hags && !follow && (now - t0 > 90000 || everFollowed)) ? 1 : 0;
            if (want != shown) {
                shown = want;
                // (no red banner across the panel: JJ had it removed 2026-12-06; the log line below still says it)
                if (hags) LOGI("HAGS is on: %s", want ? "the buffers behind the frame-generation plugin are not followed (turning HAGS off may help)" : "the mod follows the game's off-screen buffers - no warning");
            }
        }
    }
    {   // the aim combo (LT + RT held; short taps and trigger bounce do nothing): far HUD (xr_runtime.cpp) and head aim (wwm_head.cpp)
        static ULONGLONG since = 0, lastDown = 0; static bool was = false, aim = false;
        const ULONGLONG t = GetTickCount64(); unsigned short b = 0; unsigned char lt = 0, rt = 0;
        const bool down = vrkit::input::LastPad(&b, &lt, &rt) && lt > 100 && rt > 100 && !vrkit::input::GameInputBlocked();
        if (down) { if (!was) since = t; lastDown = t; if (t - since >= 120) aim = true; } else if (t - lastDown >= 150) aim = false;
        was = down; g_aimHeld.store(aim || g_config.debugAim == 1, std::memory_order_relaxed);
    }
    bool open = vrkit::menu::Update();
    { static bool tagged = false; if (!tagged && vrkit::menu::Texture()) { tagged = true; TemporalMarkModTexture(vrkit::menu::Texture()); } }
    XrPublishMenu(open ? vrkit::menu::Texture() : nullptr);
    // Diagnostic: write the menu image once, a second after it first opens.
    static int openFrames = 0; static bool dumped = false;
    openFrames = open ? openFrames + 1 : 0;
    if (open && openFrames % 15 == 14) {   // test hook: a file "menu.now" in the mod folder asks for a picture of the panel
        std::wstring p = ModDir() + L"\\menu.now";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(p.c_str());
            DumpEyeBmp(ctx, vrkit::menu::Texture(), (ModDir() + L"\\menu_rgb.bmp").c_str(), false);
            DumpEyeBmp(ctx, vrkit::menu::Texture(), (ModDir() + L"\\menu_alpha.bmp").c_str(), true);
            LOGI("menu: panel picture written");
        }
    }
    // Debug page: "Write pictures of all menu pages" - walk the cursor through every page (long pages: several
    // stops) and write the panel texture a few frames after each move. A file "menus.now" asks for the same.
    {   static std::vector<std::pair<int, int>> stops; static size_t at = 0; static int wait = 0, savePage = 0, saveSel = 0; static std::wstring dir;
        namespace mc = vrkit::menu::core;
        if (open && g_menuShots == 0 && openFrames % 15 == 7) { std::wstring p = ModDir() + L"\\menus.now"; if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(p.c_str()); g_menuShots = 1; } }
        if (g_menuShots == 1 && open) {
            stops.clear(); at = 0;
            for (int p = 0; p < mc::PageCount(); ++p) { int n = mc::PageRows(p); stops.push_back({ p, 0 }); for (int r = 8; r < n; r += 8) stops.push_back({ p, (std::min)(r + 4, n - 1) }); }
            SYSTEMTIME t; GetLocalTime(&t); wchar_t nm[64]; swprintf(nm, 64, L"menus_%04d%02d%02d_%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
            CreateDirectoryW((ModDir() + L"\\recordings").c_str(), nullptr); dir = ModDir() + L"\\recordings\\" + nm; CreateDirectoryW(dir.c_str(), nullptr);
            CopyFileW(g_cfgPath.c_str(), (dir + L"\\config.txt").c_str(), FALSE);
            mc::GetCursor(savePage, saveSel);
            if (stops.empty()) g_menuShots = 0; else { mc::SetCursor(stops[0].first, stops[0].second); wait = 4; g_menuShots = 2; }
        } else if (g_menuShots == 2) {
            if (!open) { g_menuShots = 0; LOGI("menu: pictures of all pages stopped (panel closed)"); }
            else if (--wait <= 0) {
                auto pages = vrkit::Options::Get().Pages(); int pg = stops[at].first; int part = 0; for (size_t k = 0; k < at; ++k) if (stops[k].first == pg) part++;
                std::string pn = pg < (int)pages.size() ? pages[pg] : "page"; for (auto& c : pn) if (!isalnum((unsigned char)c)) c = '_';
                wchar_t fn[96]; swprintf(fn, 96, L"\\%02d_%hs%hs.bmp", pg + 1, pn.c_str(), part == 0 ? "" : part == 1 ? "_b" : part == 2 ? "_c" : "_d");
                DumpEyeBmp(ctx, vrkit::menu::Texture(), (dir + fn).c_str(), false);
                if (++at >= stops.size()) { mc::SetCursor(savePage, saveSel); g_menuShots = 0; LOGI("menu: %zu pictures of all pages written to %ls", stops.size(), dir.c_str()); }
                else { mc::SetCursor(stops[at].first, stops[at].second); wait = 4; }
            }
        }
    }
    if (g_config.debugMenuDump && !dumped && openFrames == 60) {
        dumped = true;
        std::wstring dir = g_cfgPath.substr(0, g_cfgPath.find_last_of(L'\\'));
        DumpEyeBmp(ctx, vrkit::menu::Texture(), (dir + L"\\so6vr_menu_rgb.bmp").c_str(), false);
        DumpEyeBmp(ctx, vrkit::menu::Texture(), (dir + L"\\so6vr_menu_alpha.bmp").c_str(), true);
    }
}

} // namespace so6vr
