#include <windows.h>
#include "config.h"
#include "log.h"
#include <cstdio>
#include <cstring>
#include <cctype>

namespace fovdlss { extern int g_camMv; }   // right-eye motion vectors (dx12_fovdlss.cpp)

namespace so6vr {
float g_fakePitchDeg = 0.0f, g_fakeMoveM = 0.0f;
static vrkit::record::Settings RecordDefaults() { vrkit::record::Settings s; s.codec = "h264"; return s; }   // H.264: plays everywhere
vrkit::record::Settings g_recordSettings = RecordDefaults();
std::wstring g_poseReplayPath;

Config g_config;

static const char* kDefaultConfig =
    "# Where Winds Meet VR mod - configuration (%LOCALAPPDATA%\\WWMVR\\config.txt)\n"
    "# Lines are key = value. Lines starting with # are comments.\n"
    "\n"
    "# Master switch. 0 = mod does nothing (controller passthrough only).\n"
    "Enabled = 1\n"
    "\n"
    "# Extra detail in wwmvr.log (1 = on).\n"
    "VerboseLog = 0\n"
    "\n"
    "# Seconds between frame-statistics lines in wwmvr.log (0 = off).\n"
    "StatsIntervalSec = 10\n"
    "\n"
    "# --- Headset output ---\n"
    "# 1 = show the game in the headset through OpenXR (SteamVR).\n"
    "VROutput = 1\n"
    "\n"
    "# Virtual screen placement, in metres, relative to your seated position when the game\n"
    "# connected to the headset. Use SteamVR's 'Reset seated position' to recentre.\n"
    "ScreenDistance = 2.5\n"
    "ScreenWidth = 3.2\n"
    "ScreenHeight = 0.0\n"
    "\n"
    "# How the game is shown in the headset:\n"
    "#   Flat   = a flat virtual screen in front of you\n"
    "#   Native = full per-eye stereo (each eye rendered separately)\n"
    "#   AFR    = alternate-eye stereo: one eye per game frame (about twice the frame rate, each eye at half of it)\n"
    "#   StereoRebuild = (menu: Stereo Rebuild; FastAER also accepted) one eye drawn per game frame, the other rebuilt from it (both eyes new every frame at about the cost of one)\n"
    "# The title screen always uses the flat screen.\n"
    "# Hotkeys in game: F8 switches between Flat and this mode, F9 recentres the view.\n"
    "RenderMode = Native\n"
    "\n"
    "# Big 3D screen: the game in 3D on a screen in the room, like a 3D TV (works with Native, AFR and Stereo Rebuild).\n"
    "# Only the screen is drawn, so it runs much faster than the full view. Head turns never move the camera;\n"
    "# with Window3DLean on, leaning in or to the side looks around the screen like a window.\n"
    "Window3D = false\n"
    "Window3DDistance = 2.5\n"
    "Window3DWidth = 3.2\n"
    "Window3DLean = true\n"
    "\n"
    "# Resolution the game renders each eye at (also in the settings panel, View page):\n"
    "#   Game = the game window's size (per eye; the mod narrows the window to the headset's shape)\n"
    "#   Auto = the headset's recommended per-eye height (from SteamVR), independent of the monitor\n"
    "#   WxH  = a fixed height, e.g. 3000x3000 (the width always follows from the headset's field of view)\n"
    "RenderResolution = Auto\n"
    "# Multiplies the Auto / WxH size (0.3 - 1.5). Lower for more fps, higher for sharpness.\n"
    "RenderScale = 1.0\n"
    "\n"
    "# --- Image ---\n"
    "# The game's temporal anti-aliasing. false = sharpest image, but edges shimmer.\n"
    "TAA = true\n"
    "# TAA camera jitter (0.0 - 1.0). Lower = less TAA blur and smearing, more visible aliasing.\n"
    "TaaJitter = 1.0\n"
    "# Sharpening of the headset image (LumaSharpen): 0 = off, 0.65 = the classic default, up to 10.\n"
    "LumaSharpen = 0.0\n"
    "\n"
    "# --- Foveated rendering (NVIDIA RTX GPUs) ---\n"
    "# Fixed = shade the outer part of each eye's image at a reduced rate for more fps (centred on each lens).\n"
    "# Gaze  = the full-quality area follows your eyes (headsets with eye tracking; falls back to Fixed).\n"
    "# Off   = full rate everywhere.\n"
    "Foveation = Off\n"
    "# How coarse the outer areas are: Low, Medium or High.\n"
    "FoveationStrength = Medium\n"
    "# Radius of the full-quality centre and where the lowest rate starts (1.0 = half the image width).\n"
    "FoveationInner = 0.45\n"
    "FoveationOuter = 0.80\n"
    "\n"
    "# --- HUD (Native) ---\n"
    "# 1 = show the game's HUD on its own flat panel in front of you, 0 = leave it in the 3D image.\n"
    "HudLayer = 1\n"
    "# Panel distance and width in metres, and height offset from eye level (negative = lower).\n"
    "HudDistance = 1.5\n"
    "HudWidth = 1.5\n"
    "HudOffsetY = 0.00\n"
    "# World = fixed in front of you (F9 recentres it), Head = follows your head.\n"
    "HudAnchor = World\n"
    "# 1 = also draw the HUD on the monitor image. F10 hides/shows the HUD panel.\n"
    "HudOnDesktop = 1\n"
    "# 1 = draw the aim crosshair (D.U.M.A. aim) in the 3D view at ReticleDistance metres instead of on the\n"
    "# HUD panel, so it is not seen double.\n"
    "ReticleInScene = 1\n"
    "ReticleDistance = 10\n"
    "\n"
    "# --- Settings menu (Insert, or hold L3+R3) ---\n"
    "# Panel distance and width in metres, and height offset from eye level.\n"
    "MenuDistance = 1.0\n"
    "MenuWidth = 0.85\n"
    "MenuOffsetY = -0.05\n"
    "# World = fixed in space where it opened (turn your head to read it), Head = follows your head.\n"
    "MenuAnchor = World\n"
    "\n"
    "# 1 = real-world scale for head movement. Larger values exaggerate head movement.\n"
    "WorldScale = 1.0\n"
    "\n"
    "# 1 = keep the horizon level (the game camera's up/down tilt is removed; look up and down with\n"
    "# your head). 0 = keep the game's camera tilt.\n"
    "HorizonLock = 0\n"
    "\n"
    "# Who corrects each frame for head movement between rendering and display:\n"
    "#   Mod     = the mod warps every frame to your current head direction (recommended)\n"
    "#   Runtime = leave it to SteamVR / the headset driver\n"
    "Reprojection = Mod\n"
    "\n"
    "# Head pose prediction, in headset frames. Lower if the view lags, raise if it overshoots.\n"
    "PredictionFrames = 2.0\n"
    "\n"
    "# --- Advanced / diagnostics ---\n"
    "# Seconds between camera readouts in so6vr.log (0 = off).\n"
    "CameraProbeIntervalSec = 2\n"
    "\n"
    "# Diagnostic picture shift (0 = off). E.g. DebugLensShiftX = 0.3 moves the image sideways;\n"
    "# used once to confirm the direction convention.\n"
    "DebugLensShiftX = 0\n"
    "DebugLensShiftY = 0\n"
    "\n"
    "# Diagnostic: rotate the head pose reported to SteamVR by this many degrees (0 = off).\n"
    "DebugLayerYawDeg = 0\n"
    "\n"
    "# Diagnostic: pair each game image with the head pose of a neighbouring frame (-1, 0, 1).\n"
    "# Leave at 0 unless asked to test.\n"
    "FrameMatchOffset = 0\n"
    "\n"
    "# Set to -1 if the head-tracked picture sits too high or low (vertical off-centre fix).\n"
    "LensShiftYSign = 1\n"
    "\n"
    "# 1 = put the game's own camera back right after each frame is prepared (older behaviour;\n"
    "# can cause parts of the picture to follow your head). Leave at 0.\n"
    "RestoreCameraAfterPrepare = 0\n"
    "\n"
    "# D3D11 multithread protection (1 = on). Leave at 0: turning it on hides the game's\n"
    "# rendering from the mod's hooks. Only for troubleshooting SteamVR problems.\n"
    "D3DMultithreadProtect = 0\n"
    "\n"
    "# Debug recorder (settings panel, last page \"Debug\"): records what the headset shows, both eyes side by\n"
    "# side, for problem reports. Each recording gets its own folder %LOCALAPPDATA%\\WWMVR\\recordings\\capture_<time>\n"
    "# with the video, head poses (.csv), the detailed log of that time, eye pictures and shader constants.\n"
    "# Ctrl+F12 = record RecordCaptureSec seconds.  Ctrl+F11 = save what was just seen (last RecordReplaySec s).\n"
    "RecordEnable = 1\n"
    "RecordCaptureSec = 30\n"
    "RecordReplaySec = 30\n"
    "# 1 = draw the HUD panel into the video as well (approximate placement)\n"
    "RecordHud = 0\n";

static std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char)s[a])) ++a;
    while (b > a && isspace((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

static bool EqNoCase(const std::string& a, const char* b) {
    return _stricmp(a.c_str(), b) == 0;
}

const char* ModeName(int mode) {
    switch (mode) {
    case Config::Flat: return "Flat";
    case Config::Mono: return "Mono";
    case Config::AER: return "AER";
    case Config::Native: return "Native";
    default: return "?";
    }
}

bool LoadConfigPath(const std::wstring& path, bool createDefault);
void LoadConfig(const std::wstring& gameDir) { LoadConfigPath(gameDir + L"\\config.txt", true); }
// Also used for "live.txt" in the mod folder: the same keys, applied while the game runs (tests switch settings
// between two dumps of the same scene with it). Keys read only at start-up have no effect there.
bool LoadConfigPath(const std::wstring& path, bool createDefault) {
    bool recTouched = false;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"r") != 0 || !f) {
        if (!createDefault) return false;
        LOGI("config.txt not found, writing defaults");
        FILE* w = nullptr;
        if (_wfopen_s(&w, path.c_str(), L"w") == 0 && w) { fputs(kDefaultConfig, w); fclose(w); }
        // ... and read them: until 0.10.22 the first start ended here, with nothing of the file applied and the
        // flat screen as the running mode whatever RenderMode said (test 259) - the second start was the first
        // one in VR.
        f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"r") != 0 || !f) { g_config.activeMode = g_config.renderMode; return false; }
    }
    char buf[512];
    int lineNo = 0;
    while (fgets(buf, sizeof(buf), f)) {
        ++lineNo;
        std::string line = Trim(buf);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) { LOGW("config.txt line %d ignored (no '=')", lineNo); continue; }
        std::string key = Trim(line.substr(0, eq));
        std::string val = Trim(line.substr(eq + 1));
        size_t hash = val.find('#');
        if (hash != std::string::npos) val = Trim(val.substr(0, hash));
        int iv = atoi(val.c_str());
        // booleans: 1/0, true/false, yes/no, on/off (the in-game menu writes true/false)
        bool bv = iv != 0 || EqNoCase(val, "true") || EqNoCase(val, "yes") || EqNoCase(val, "on");
        float fv = (float)atof(val.c_str());
        if      (EqNoCase(key, "Enabled"))          g_config.enabled = bv;
        else if (vrkit::record::ApplyConfigKey(g_recordSettings, key.c_str(), val.c_str())) { recTouched = true; }
        else if (EqNoCase(key, "DebugPoseReplay")) g_poseReplayPath.assign(val.begin(), val.end());
        else if (EqNoCase(key, "VerboseLog"))       g_config.verboseLog = bv;
        else if (EqNoCase(key, "StatsIntervalSec")) g_config.statsIntervalSec = iv < 0 ? 0 : iv;
        else if (EqNoCase(key, "VROutput"))         g_config.vrOutput = bv;
        else if (EqNoCase(key, "ScreenDistance"))   g_config.screenDistance = fv < 0.3f ? 0.3f : fv;
        else if (EqNoCase(key, "ScreenWidth"))      g_config.screenWidth = fv < 0.2f ? 0.2f : fv;
        else if (EqNoCase(key, "ScreenHeight"))     g_config.screenHeight = fv;
        else if (EqNoCase(key, "CameraProbeIntervalSec")) g_config.cameraProbeIntervalSec = iv < 0 ? 0 : iv;
        else if (EqNoCase(key, "DebugLensShiftX"))  g_config.debugLensShiftX = fv;
        else if (EqNoCase(key, "DebugLensShiftY"))  g_config.debugLensShiftY = fv;
        else if (EqNoCase(key, "RenderResolution")) {
            unsigned w = 0, h = 0;
            if (EqNoCase(val, "Auto")) g_config.renderResMode = Config::ResAuto;
            else if (EqNoCase(val, "Game")) g_config.renderResMode = Config::ResGame;
            else if (sscanf(val.c_str(), "%ux%u", &w, &h) == 2 && w >= 320 && h >= 240) { g_config.renderResMode = Config::ResExplicit; g_config.renderResW = w; g_config.renderResH = h; }
            else LOGW("config: RenderResolution '%s' not understood (Auto, Game or WxH)", val.c_str());
        }
        else if (EqNoCase(key, "ResProbe")) { extern int g_resProbe; g_resProbe = iv; }
        else if (EqNoCase(key, "RenderResolutionMode")) {   // written by the settings panel
            if (EqNoCase(val, "Game")) g_config.renderResMode = Config::ResGame;
            else if (EqNoCase(val, "Auto")) g_config.renderResMode = Config::ResAuto;
        }
        else if (EqNoCase(key, "HudLayer")) g_config.hudLayer = bv;
        else if (EqNoCase(key, "FoveatedDlss")) g_config.fovDlss = bv;
        else if (EqNoCase(key, "FoveatedDlssSize")) g_config.fovDlssSize = fv < 0.2f ? 0.2f : (fv > 1.0f ? 1.0f : fv);
        else if (EqNoCase(key, "FoveatedDlssBorder")) g_config.fovDlssBorder = bv;
        else if (EqNoCase(key, "FoveatedRendering")) g_config.fovRender = EqNoCase(val, "Mild") ? 1 : EqNoCase(val, "Medium") ? 2 : EqNoCase(val, "Strong") ? 3 : (iv >= 1 && iv <= 3 ? iv : 0);
        else if (EqNoCase(key, "CameraLockedFlat")) { extern int g_camLockFlat; g_camLockFlat = bv ? 1 : iv; }
        else if (EqNoCase(key, "FlatToggleCombo")) {   // Off / L3+LT / L3+Start / R3+Back (also 0-3; true = L3+LT as before 0.10.33)
            extern int g_flatCombo; std::string v; for (char ch : val) if (ch != ' ' && ch != '+') v += (char)tolower((unsigned char)ch);
            g_flatCombo = v == "l3lt" ? 1 : v == "l3start" ? 2 : v == "r3back" ? 3 : v == "off" ? 0 : bv ? 1 : (iv >= 0 && iv <= 3 ? iv : 0);
        }
        else if (EqNoCase(key, "DumpDiv")) { extern int g_dumpDiv; g_dumpDiv = iv; }
        else if (EqNoCase(key, "RightEyeGrassFix")) { extern int g_grassFix; g_grassFix = bv ? 1 : 0; }   // right eye reuses the left eye's grass bending map (dx12_probe.cpp)
        else if (EqNoCase(key, "RightEyeMotionFix")) { fovdlss::g_camMv = iv < 0 ? 0 : (iv > 4 ? 4 : iv); }   // 0 off, 2 camera motion only, 4 camera + left eye object motion (default)
        else if (EqNoCase(key, "PerEyeHistory")) { extern int g_d12History; g_d12History = bv ? 2 : 1; }
        else if (EqNoCase(key, "D12History")) { extern int g_d12History; g_d12History = iv; }
        else if (EqNoCase(key, "DlssPreset")) { int n = 0; if (val.size() == 1 && isalpha((unsigned char)val[0])) n = toupper((unsigned char)val[0]) - 'A' + 1; else if (iv > 0 && iv < 27) n = iv; g_config.dlssPreset = n; }
        else if (EqNoCase(key, "FoveatedRenderingCentre")) g_config.fovRenderInner = fv < 0.2f ? 0.2f : (fv > 0.9f ? 0.9f : fv);
        else if (EqNoCase(key, "HudOnDesktop")) g_config.hudOnDesktop = bv;
        else if (EqNoCase(key, "ReticleInScene")) g_config.reticleInScene = bv;
        else if (EqNoCase(key, "ReticleDistance")) g_config.reticleDistance = fv < 0.5f ? 0.5f : (fv > 200.0f ? 200.0f : fv);
        else if (EqNoCase(key, "HudDistance")) g_config.hudDistance = fv < 0.2f ? 0.2f : (fv > 20.0f ? 20.0f : fv);
        else if (EqNoCase(key, "HudWidth")) g_config.hudWidth = fv < 0.1f ? 0.1f : (fv > 20.0f ? 20.0f : fv);
        else if (EqNoCase(key, "HudOffsetY")) g_config.hudOffsetY = fv;
        else if (EqNoCase(key, "AimHud")) g_config.aimHud = bv;
        else if (EqNoCase(key, "AimWith")) g_config.aimWith = (EqNoCase(val, "Head") || EqNoCase(val, "1")) ? 1 : 0;
        else if (EqNoCase(key, "AimSteer")) g_config.aimSteer = (EqNoCase(val, "Mouse") || EqNoCase(val, "0")) ? 0 : 1;
        else if (EqNoCase(key, "DebugAim")) g_config.debugAim = iv;
        else if (EqNoCase(key, "DebugHags")) g_config.debugHags = iv;
        else if (EqNoCase(key, "AimHudDistance")) g_config.aimHudDistance = fv < 0.5f ? 0.5f : (fv > 100.0f ? 100.0f : fv);
        else if (EqNoCase(key, "MenuDistance")) g_config.menu.distance = fv < 0.3f ? 0.3f : (fv > 5.0f ? 5.0f : fv);
        else if (EqNoCase(key, "HudAlphaFix")) g_config.hudAlphaFix = bv;
        else if (EqNoCase(key, "ReplayGpuSync")) g_config.replayGpuSync = bv;
        else if (EqNoCase(key, "PatchFullResOnly")) g_config.patchFullResOnly = bv;
        else if (EqNoCase(key, "QueryWait")) g_config.queryWait = bv;
        else if (EqNoCase(key, "MouseFix")) g_config.mouseFix = bv;
        else if (EqNoCase(key, "DebugMenuDump")) g_config.debugMenuDump = bv;
        else if (EqNoCase(key, "MenuOffsetY")) g_config.menu.offsetY = fv < -2.0f ? -2.0f : (fv > 3.0f ? 3.0f : fv);
        else if (EqNoCase(key, "MenuAnchor")) g_config.menu.anchor = EqNoCase(val, "Head") ? 1 : 0;
        else if (EqNoCase(key, "MenuWidth")) g_config.menu.width = fv < 0.2f ? 0.2f : (fv > 4.0f ? 4.0f : fv);
        else if (EqNoCase(key, "HudAnchor")) g_config.hudAnchor = EqNoCase(val, "Head") ? 1 : 0;
        else if (EqNoCase(key, "TAA")) g_config.taa = bv;
        else if (EqNoCase(key, "StereoHistoryAll")) g_config.stereoHistoryAll = bv;
        else if (EqNoCase(key, "StereoHistoryUav")) g_config.stereoHistoryUav = bv;
        else if (EqNoCase(key, "DebugHistLog")) g_config.debugHistLog = iv;
        else if (EqNoCase(key, "DebugDumpKey")) g_config.debugDumpKey = bv;
        else if (EqNoCase(key, "DebugFakePad")) g_config.debugFakePad = bv;
        else if (EqNoCase(key, "DebugPimaxEyes")) g_config.debugPimaxEyes = bv;
        else if (EqNoCase(key, "PatchScreenUV")) g_config.patchScreenUV = bv;
        else if (EqNoCase(key, "DebugFakeHeadPitchDeg")) g_fakePitchDeg = fv;
        else if (EqNoCase(key, "DebugFakeHeadMoveM")) g_fakeMoveM = fv;
        else if (EqNoCase(key, "MatchWindowAspect")) { extern int g_matchAspect; g_matchAspect = iv; }
        else if (EqNoCase(key, "WorldMarks")) { extern int g_worldMarks; g_worldMarks = EqNoCase(val, "On the HUD panel") ? 0 : EqNoCase(val, "On the enemy, far") ? 1 : EqNoCase(val, "On the enemy") ? 2 : (iv >= 0 && iv <= 2 && val[0] >= '0' && val[0] <= '9') ? iv : 2; }   // dx12_bridge.cpp: enemy marks 0 = on the HUD panel, 1 = in the eye pictures, 2 = and with their distance
        else if (EqNoCase(key, "CameraKeepSize")) { extern int g_camKeepSize; g_camKeepSize = iv; }   // wwm_camera.cpp (1 = the culling camera keeps its own picture size; 0 = as before 0.10.48: enemy marks vanish)
        else if (EqNoCase(key, "CullFovMargin")) { extern float g_cullMargin; g_cullMargin = fv; }
        else if (EqNoCase(key, "FixCameraPosition")) { extern int g_fixCamPos; g_fixCamPos = iv; }
        else if (EqNoCase(key, "MirrorProjectionCamera")) { extern int g_mirrorProjCam; g_mirrorProjCam = iv; }
        else if (EqNoCase(key, "CameraPositionField")) { extern int g_camPosField; g_camPosField = iv; }
        else if (EqNoCase(key, "DebugGameEye")) { extern int g_debugGameEye; g_debugGameEye = iv; }
        else if (EqNoCase(key, "StereoRelRowsPure")) { extern int g_relPure; g_relPure = iv; }
        else if (EqNoCase(key, "HideFadedObjects")) { extern int g_hideFaded; g_hideFaded = iv; }
        else if (EqNoCase(key, "FadeCutoff")) { extern float g_fadeCutoff; g_fadeCutoff = (float)atof(val.c_str()); }
        else if (EqNoCase(key, "MenuSkin")) { extern int g_menuSkin; g_menuSkin = iv; }
        else if (EqNoCase(key, "ShaderDump")) { extern int g_shaderDump; g_shaderDump = iv; }
        else if (EqNoCase(key, "StereoPosDiag")) { extern int g_posDiag; g_posDiag = iv; }
        else if (EqNoCase(key, "StereoPatchPosition")) { extern int g_patchPos; g_patchPos = iv; }
        else if (EqNoCase(key, "SymmetricFov")) { extern int g_symmetricFov; g_symmetricFov = iv; }
        else if (EqNoCase(key, "FastAerDebug")) { extern int g_aerDebug; g_aerDebug = iv; }
        else if (EqNoCase(key, "FastAerSeamless")) { extern int g_aerSeamless; g_aerSeamless = iv; }
        else if (EqNoCase(key, "FrameCap")) { extern int g_frameCap; g_frameCap = iv; }   // alternate-eye modes: 1 = headset refresh rate, 0 = off, N = N fps
        else if (EqNoCase(key, "DlssPerEye")) { extern int g_dlssPerEye; g_dlssPerEye = iv; }
        else if (EqNoCase(key, "FastAerHistory")) { extern int g_aerHistory; g_aerHistory = iv; }
        else if (EqNoCase(key, "FastAerGapReach")) { extern float g_aerReach; g_aerReach = (float)atof(val.c_str()); }
        else if (EqNoCase(key, "FastAerDepthTrace")) { extern int g_aerDepthTrace; g_aerDepthTrace = iv; }
        else if (EqNoCase(key, "StereoHistoryMax")) g_config.stereoHistoryMax = iv < 0 ? 0 : (iv > 64 ? 64 : iv);
        else if (EqNoCase(key, "Foveation")) g_config.foveation = (EqNoCase(val, "Gaze") || EqNoCase(val, "Eye") || iv == 2) ? 2 : (EqNoCase(val, "Fixed") || EqNoCase(val, "true") || EqNoCase(val, "on") || iv == 1) ? 1 : 0;
        else if (EqNoCase(key, "DebugFakeGaze")) g_config.debugFakeGaze = bv;
        else if (EqNoCase(key, "FoveationPath")) g_config.foveationPath = iv == 2 ? 2 : 1;   // 2 crashes the game (tests 0.9.26 / 180); for experiments only
        else if (EqNoCase(key, "FoveationStrength")) g_config.foveationStrength = EqNoCase(val, "Low") ? 0 : EqNoCase(val, "High") ? 2 : 1;
        else if (EqNoCase(key, "FoveationInner")) g_config.foveationInner = fv < 0.05f ? 0.05f : (fv > 3.0f ? 3.0f : fv);
        else if (EqNoCase(key, "FoveationOuter")) g_config.foveationOuter = fv < 0.05f ? 0.05f : (fv > 3.0f ? 3.0f : fv);
        else if (EqNoCase(key, "TaaJitter")) g_config.taaJitter = fv < 0.0f ? 0.0f : (fv > 1.0f ? 1.0f : fv);
        else if (EqNoCase(key, "Sharpen") || EqNoCase(key, "LumaSharpen")) g_config.sharpen = fv < 0.0f ? 0.0f : (fv > 10.0f ? 10.0f : fv);
        else if (EqNoCase(key, "RenderScale")) g_config.renderScale = fv < 0.25f ? 0.25f : (fv > 3.0f ? 3.0f : fv);
        else if (EqNoCase(key, "StereoDumpRepeat")) { extern int g_dumpRepeat; g_dumpRepeat = iv; }
        else if (EqNoCase(key, "StereoHistoryMax")) { extern int g_histMax; g_histMax = iv; }
        else if (EqNoCase(key, "StereoHistory")) { extern int g_histSwap; g_histSwap = iv; }
        else if (EqNoCase(key, "StereoExtraCamSkip")) { extern int g_extraSkip; g_extraSkip = iv; }
        else if (EqNoCase(key, "StereoSkipShadowLists")) { extern int g_skipShadow; g_skipShadow = iv; }
        else if (EqNoCase(key, "StereoPatchEarly")) { extern int g_patchEarly; g_patchEarly = iv; }
        else if (EqNoCase(key, "StereoPrevSwap")) { extern int g_prevSwapOn; g_prevSwapOn = iv; }
        else if (EqNoCase(key, "D12Test")) { extern int g_d12Test; g_d12Test = iv; }
        else if (EqNoCase(key, "D12HudLayer")) { extern int g_d12Hud; g_d12Hud = iv; }
        else if (EqNoCase(key, "D12Wait")) { extern int g_d12Wait; g_d12Wait = iv; }
        else if (EqNoCase(key, "FollowWrapperBuffers")) { extern int g_followWrap; g_followWrap = iv; }                  // off-screen wrapper (HAGS / Streamline): 1 auto, 0 off
        else if (EqNoCase(key, "TitleFlat")) { extern int g_titleFlat; g_titleFlat = iv; }
        else if (EqNoCase(key, "D12SkipShadows")) { extern int g_skipShadows; g_skipShadows = iv; }
        else if (EqNoCase(key, "D12Snapshot")) { extern int g_d12Snap; g_d12Snap = iv; }
        else if (EqNoCase(key, "D12SnapIncremental")) { extern int g_snapInc; g_snapInc = bv ? 1 : 0; }   // 0.10.58
        else if (EqNoCase(key, "D12SnapThreads")) { extern int g_snapThreads; g_snapThreads = iv < 0 ? 0 : (iv > 8 ? 8 : iv); }   // 0.10.58
        else if (EqNoCase(key, "D12CopyLog")) { extern int g_copyLog; g_copyLog = iv; }
        else if (EqNoCase(key, "D12PatchThreads")) { extern int g_patchThreads; g_patchThreads = iv; }
        else if (EqNoCase(key, "StereoUvGroups")) { extern int g_uvGroups; g_uvGroups = iv; }
        else if (EqNoCase(key, "StereoGroupDiag")) { extern int g_groupDiag; g_groupDiag = iv; }
        else if (EqNoCase(key, "StereoBlockRelTest")) { extern int g_blockRel; g_blockRel = iv; }
        else if (EqNoCase(key, "StereoOldShortcut")) { extern int g_oldShortcut; g_oldShortcut = iv; }
        else if (EqNoCase(key, "StereoOriginMono")) { extern int g_originMono; g_originMono = iv; }
        else if (EqNoCase(key, "StereoTestZero")) { extern int g_testZero; g_testZero = iv; }
        else if (EqNoCase(key, "StereoTestShift")) { extern float g_testShift; g_testShift = fv; }
        else if (EqNoCase(key, "StereoUploadMode")) { extern int g_stereoUpload; g_stereoUpload = iv; }
        else if (EqNoCase(key, "StereoPatchGroups")) { extern int g_stereoGroups; g_stereoGroups = iv; }
        else if (EqNoCase(key, "StereoReplay")) { extern int g_stereoReplay; extern bool g_stereoOn; g_stereoReplay = iv; g_stereoOn = g_stereoOn || iv != 0; }
        else if (EqNoCase(key, "StereoIpd")) { extern float g_stereoIpd; g_stereoIpd = float(atof(val.c_str())); }
        else if (EqNoCase(key, "StereoWorldUnitsPerMetre")) { extern float g_stereoUnits; g_stereoUnits = float(atof(val.c_str())); }
        else if (EqNoCase(key, "DebugDumpEyesAtSec")) { extern int g_stereoDumpAt; g_stereoDumpAt = iv; }
        else if (EqNoCase(key, "HeadDebugAxes")) { extern int g_headDebugAxes; g_headDebugAxes = iv; }
        else if (EqNoCase(key, "CameraLog")) { extern int g_cameraLog; g_cameraLog = iv; }
        else if (EqNoCase(key, "TraceFrameAtSec")) { extern int g_traceFrameAtSec; g_traceFrameAtSec = iv; }
        else if (EqNoCase(key, "CameraSearch")) { extern int g_cameraSearch; g_cameraSearch = iv; }
        else if (EqNoCase(key, "DumpExeAfterSec")) { extern int g_dumpExeAfterSec; g_dumpExeAfterSec = iv; }
        else if (EqNoCase(key, "RenderMode")) {
            extern int g_afr;
            if (EqNoCase(val, "StereoRebuild") || EqNoCase(val, "Stereo Rebuild") || EqNoCase(val, "FastAER") || EqNoCase(val, "Fast AER") || EqNoCase(val, "FastAFR")) { g_config.renderMode = Config::Native; g_afr = 2; }
            else if (EqNoCase(val, "AFR") || EqNoCase(val, "AER")) { g_config.renderMode = Config::Native; g_afr = 1; }
            else if (EqNoCase(val, "Native")) { g_config.renderMode = Config::Native; g_afr = 0; }
            else if (EqNoCase(val, "Flat"))   g_config.renderMode = Config::Flat;
            else if (EqNoCase(val, "Mono"))   g_config.renderMode = Config::Mono;
            else if (iv >= 0 && iv <= 3 && !val.empty() && isdigit((unsigned char)val[0])) g_config.renderMode = iv;
            else LOGW("config.txt line %d: RenderMode '%s' not recognised (use Flat, Native or AFR)", lineNo, val.c_str());
        }
        else if (EqNoCase(key, "LoadingStartFlat")) { extern int g_loadStartFlat; g_loadStartFlat = bv ? 1 : 0; }   // LOADSTART: 3D starts on the flat 16:9 screen until gameplay shows
        else if (EqNoCase(key, "LoadingDetectInPlay")) { extern int g_loadDetectInPlay; g_loadDetectInPlay = bv ? 1 : 0; }   // 0.10.56
        else if (EqNoCase(key, "LoadingAsScreen"))  { extern int g_loadAsScreen; g_loadAsScreen = bv ? 1 : 0; }   // LOADSCREEN: loading screen on the flat 16:9 screen
        else if (EqNoCase(key, "LoadingExitReadings")) { extern int g_loadExitN; g_loadExitN = iv < 1 ? 1 : (iv > 30 ? 30 : iv); }   // QUICKEXIT
        else if (EqNoCase(key, "LoadingExitCover")) { extern float g_loadExitCover; g_loadExitCover = fv < 0.05f ? 0.05f : (fv > 0.84f ? 0.84f : fv); }   // QUICKEXIT
        else if (EqNoCase(key, "LoadingKeepWindow")) { extern int g_loadKeep; g_loadKeep = bv ? 1 : 0; }   // LOADKEEP: game window stays 16:9 until gameplay
        else if (EqNoCase(key, "LoadingHoldWindow")) { extern int g_loadHoldOn; g_loadHoldOn = bv ? 1 : 0; }   // LOADHOLD (off: both hags9 runs with it hung)
        else if (EqNoCase(key, "LoadingBand"))      { extern int g_loadBand; g_loadBand = iv < 0 ? 0 : (iv > 2 ? 2 : iv); }   // LOADSCREEN: square loading picture cropped to 16:9 (1) or whole (0)
        else if (EqNoCase(key, "LoadingCover"))     { extern float g_loadCover; g_loadCover = fv < 0.3f ? 0.3f : (fv > 1.0f ? 1.0f : fv); }
        else if (EqNoCase(key, "XrNewFramesOnly"))  { extern int g_xrNewOnly; g_xrNewOnly = bv ? 1 : 0; }   // VDFPS: headset frames only for new game pictures
        else if (EqNoCase(key, "SafeExit")) { extern int g_safeExit; g_safeExit = bv ? 1 : 0; }   // 0.10.54: wait for the GPU before the process exits
        else if (EqNoCase(key, "WindowFillScreen")) { extern int g_winFill; g_winFill = bv ? 1 : 0; }   // 0.10.52
        else if (EqNoCase(key, "FlatWindowRestore")) { extern int g_flatRestore; g_flatRestore = bv ? 1 : 0; }   // 0.10.52
        else if (EqNoCase(key, "AfrEyesWithoutReplay")) { extern int g_afrEyes; g_afrEyes = bv ? 1 : 0; }   // 0.10.52
        else if (EqNoCase(key, "ScreenInEyes"))     { extern int g_screenInEyes; g_screenInEyes = bv ? 1 : 0; }   // SCREENROOM: title / flat screen drawn into the eyes (1) or a quad layer (0)
        else if (EqNoCase(key, "Window3D"))         { extern int g_win3d; g_win3d = bv ? 1 : 0; }
        else if (EqNoCase(key, "Window3DDistance")) { extern float g_winDist; g_winDist = fv < 0.8f ? 0.8f : (fv > 8.0f ? 8.0f : fv); }
        else if (EqNoCase(key, "Window3DWidth"))    { extern float g_winWidth; g_winWidth = fv < 0.8f ? 0.8f : (fv > 10.0f ? 10.0f : fv); }
        else if (EqNoCase(key, "Window3DLean"))     { extern int g_winLean; g_winLean = bv ? 1 : 0; }
        else if (EqNoCase(key, "Window3DResolution")) { extern float g_winRes; g_winRes = fv < 0.0f ? 0.0f : (fv > 3.0f ? 3.0f : fv); LOGI("window: 3D screen resolution x%.2f%s", g_winRes, g_winRes < 0.05f ? " (off: full headset size)" : ""); }
        else if (EqNoCase(key, "Window3DGameView")) { extern int g_winGameView; g_winGameView = bv ? 1 : 0; LOGI("window: 3D screen shows %s", bv ? "the game's own view" : "the screen's own angle"); }
        else if (EqNoCase(key, "Window3DInEyes"))   { extern int g_winInEyes; g_winInEyes = bv ? 1 : 0; LOGI("window: 3D screen %s", bv ? "drawn into the eyes" : "as per-eye quad layers (old)"); }
        else if (EqNoCase(key, "RestoreCameraAfterPrepare")) g_config.restoreCameraAfterPrepare = bv;
        else if (EqNoCase(key, "WorldScale"))       g_config.worldScale = fv < 0.05f ? 0.05f : fv;
        else if (EqNoCase(key, "HorizonLock"))      g_config.horizonLock = bv;
        else if (EqNoCase(key, "PredictionFrames")) g_config.predictionFrames = fv < 0 ? 0 : fv;
        else if (EqNoCase(key, "FrameMatchOffset")) g_config.frameMatchOffset = iv < -2 ? -2 : (iv > 2 ? 2 : iv);
        else if (EqNoCase(key, "Reprojection")) {
            if (EqNoCase(val, "Runtime") || val == "0") g_config.reprojection = 0;
            else if (EqNoCase(val, "Mod") || val == "1") g_config.reprojection = 1;
            else LOGW("config.txt line %d: Reprojection '%s' not recognised (use Runtime or Mod)", lineNo, val.c_str());
        }
        else if (EqNoCase(key, "DebugLayerYawDeg")) g_config.debugLayerYawDeg = fv;
        else if (EqNoCase(key, "DebugFakeHeadYawDeg")) g_config.debugFakeHeadYawDeg = fv;
        else if (EqNoCase(key, "DebugFakeHeadHz"))  g_config.debugFakeHeadHz = fv;
        else if (EqNoCase(key, "DebugRenderViewYawDeg")) g_config.debugRenderViewYawDeg = fv;
        else if (EqNoCase(key, "DebugReplay"))      g_config.debugReplay = iv;
        else if (EqNoCase(key, "ReplayUavMaxBytes")) g_config.replayUavMaxBytes = unsigned(iv < 0 ? 0 : iv);
        else if (EqNoCase(key, "ReplayUavMaxTexels")) g_config.replayUavMaxTexels = unsigned(iv < 0 ? 0 : iv);
        else if (EqNoCase(key, "ReplayReuploadBuffers")) g_config.replayReuploadBuffers = bv;
        else if (EqNoCase(key, "DebugDumpEyesAt")) g_config.debugDumpEyesAt = iv;
        else if (EqNoCase(key, "DebugDesktopEye")) g_config.debugDesktopEye = iv;
        else if (EqNoCase(key, "StereoHistoryFix")) g_config.stereoHistoryFix = bv;
        else if (EqNoCase(key, "DebugLatTrack")) g_config.debugLatTrack = bv;
        else if (EqNoCase(key, "ReplayRestoreMask")) g_config.replayRestoreMask = iv;
        else if (EqNoCase(key, "ReplayRestoreState")) g_config.replayRestoreState = bv;
        else if (EqNoCase(key, "DebugReplayViewSetup")) g_config.debugReplayViewSetup = bv;
        else if (EqNoCase(key, "DebugReplayYawDeg")) g_config.debugReplayYawDeg = fv;
        else if (EqNoCase(key, "RenderDocPath")) {
            wchar_t w[MAX_PATH]; MultiByteToWideChar(CP_UTF8, 0, val.c_str(), -1, w, MAX_PATH); g_config.renderDocPath = w;
        }
        else if (EqNoCase(key, "RenderDocCaptureFrame")) g_config.renderDocCaptureFrame = iv;
        else if (EqNoCase(key, "RenderDocCaptureCount")) g_config.renderDocCaptureCount = iv;
        else if (EqNoCase(key, "DebugStacks"))      g_config.debugStacks = bv;
        else if (EqNoCase(key, "LensShiftYSign"))   g_config.lensShiftYSign = fv < 0 ? -1.0f : 1.0f;
        else if (EqNoCase(key, "D3DMultithreadProtect")) g_config.d3dMultithreadProtect = bv;
        else if (EqNoCase(key, "StereoBlockRel") || EqNoCase(key, "ResScreenLie")) { }   // retired test keys
        else LOGW("config.txt line %d: unknown key '%s'", lineNo, key.c_str());
    }
    fclose(f);
    if (recTouched && !createDefault) {   // live.txt: recorder keys apply at once
        // codec / size / bitrate are fixed by the mod (xr_runtime.cpp); a restart of the encoder only when needed
        // (test 157: a restart for nothing, with the bitrate from here, crashed inside NVIDIA's encoder)
        auto& rc = vrkit::record::Config();
        rc.captureSec = g_recordSettings.captureSec;
        if (rc.enable != g_recordSettings.enable || rc.hud != g_recordSettings.hud || rc.replaySec != g_recordSettings.replaySec) {
            rc.enable = g_recordSettings.enable; rc.hud = g_recordSettings.hud; rc.replaySec = g_recordSettings.replaySec;
            vrkit::record::SettingsChanged();
        }
    }
    // Mono still works when set by hand in config.txt (undocumented: not release quality, hidden from the menu).
    if (g_config.renderMode == Config::AER)
        LOGW("RenderMode AER is not implemented yet; running as Mono");
    g_config.activeMode = g_config.renderMode;
    LOGI("config: Enabled=%d VerboseLog=%d StatsIntervalSec=%d VROutput=%d Screen dist=%.2f width=%.2f height=%.2f MTProtect=%d CamProbe=%ds LensShift=(%.2f,%.2f) RenderMode=%s RestoreCam=%d WorldScale=%.2f HorizonLock=%d Prediction=%.2f ShiftYSign=%.0f FrameMatchOffset=%d Reprojection=%s DebugLayerYaw=%.1f FakeHead=%.1fdeg@%.2fHz",
         g_config.enabled, g_config.verboseLog, g_config.statsIntervalSec, g_config.vrOutput,
         g_config.screenDistance, g_config.screenWidth, g_config.screenHeight, g_config.d3dMultithreadProtect,
         g_config.cameraProbeIntervalSec, g_config.debugLensShiftX, g_config.debugLensShiftY,
         ModeName(g_config.renderMode), g_config.restoreCameraAfterPrepare, g_config.worldScale, g_config.horizonLock, g_config.predictionFrames, g_config.lensShiftYSign, g_config.frameMatchOffset,
         g_config.reprojection ? "Mod" : "Runtime", g_config.debugLayerYawDeg,
         g_config.debugFakeHeadYawDeg, g_config.debugFakeHeadHz);
    return true;
}

} // namespace so6vr
