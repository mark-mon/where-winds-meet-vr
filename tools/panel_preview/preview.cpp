// Offline preview of the in-headset settings panel, drawn by the REAL vrkit menu code (vrkit_menu.cpp + core + skin,
// D3D11 on a WARP device) into its texture, read back and written as BMP pictures over a fake game picture.
// The options mirror src/mod/menu_options.cpp (labels, pages, order) with dummy values. Build + run: build.sh.
//   preview.exe <out folder>
#include <windows.h>
#include <d3d11.h>
#include <cstdio>
#include <cmath>
#include <string>
#include <vector>
#include "MinHook.h"
#include "vrkit_options.h"
#include "vrkit_menu.h"
#include "vrkit_menu_core.h"
#include "vrkit_menu_placement.h"
#include "menu_look.h"

namespace so6vr {
extern const unsigned char g_fontAlegreyaRegular[], g_fontAlegreyaItalic[], g_fontAlegreyaMedium[];
extern const int g_fontAlegreyaRegularSize, g_fontAlegreyaItalicSize, g_fontAlegreyaMediumSize;
}

namespace {
// dummy settings (stand-ins for g_config and the mod's globals)
std::string modeStr = "Recon", rPreset = "performance", rDepth = "auto", resStr = "Auto", actual = "2016x2240, upscaled to 2448x2648", presetStr = "K", fovStr = "Mild", reproj = "Mod",
            combo = "L3 + LT", aimWith = "Head", steer = "Right stick", hudAnchor = "World", vidLen = "60";
float worldScale = 1.0f, renderScale = 1.25f, sharpen = 0.65f, fovSize = 0.6f, fovInner = 0.5f, pred = 2.0f, hudDist = 1.5f, hudW = 1.5f, hudY = 0.0f,
      aimDist = 10.f, stereoUnits = 1.f, cull = 1.f;
bool horizon = false, fovDlss = true, fovBorder = false, camLock = true, hudLayer = true, hudDesk = true, aimHud = true, eyeHist = false;
bool t1 = true, t2 = true, t3 = true, t4 = true, t5 = true, t6 = true, t7 = true, t8 = false, t9 = true;
int stats = 10;
float rMargin = 1.f, rOver = 0.f, rPar = 1.f, rGap = 1.f, rNear = 0.35f, rSharp = 0.f, rHudOp = 0.6f, rHudD = 2.2f, winD = 2.5f, winW = 3.2f, rAh = 0, rAv = 0;
bool rHist = true, rLf = true, rSplit = true, rFront = false, rFlat = false, rFoot = true, rClassic = false, win3d = true, winLean = true;
int rGuard = 1, rReach = 64, rDbg = 0;
vrkit::menu::Placement menuPl;

void Register() {
    auto& o = vrkit::Options::Get();
    auto& mode = o.AddChoice("View", "RenderMode", "How the game is shown", &modeStr, {"Flat", "Native", "FastAER", "AFR"},
        "Flat screen: the game on a big screen in front of you. Native stereo: real 3D, both eyes drawn every frame. Alternate eye: one eye per frame - about twice the frame rate, but each eye is updated at half of it. Stereo reconstruction: one eye drawn per frame, the other rebuilt from it - both eyes move at the full frame rate (needs DLSS on in the game).");
    mode.choiceLabels = {"Flat screen", "Native stereo", "Stereo rebuild", "Alternate eye (AFR)"};
    // (mirrors RegisterReconAndScreen in src/mod/menu_options.cpp)
    o.AddFloat("View", "recon_aer_margin", "Other eye's edge drawn", &rMargin, 0.0f, 1.0f, 0.05f, 2, "How much of the other eye's outer edge the drawn eye also draws. 1 = all of it: no\nguessed strip at the edge, but the game renders about 1.3 x wider.");
    o.AddFloat("View", "recon_aer_overscan", "Outer edge overscan", &rOver, 0.0f, 0.3f, 0.01f, 2, "Draws a little past each eye's outer edge, for quick head turns.");
    o.AddFloat("View", "recon_parallax", "Depth strength", &rPar, 0.0f, 1.5f, 0.05f, 2, "How far apart the rebuilt eye is from the drawn one. 1 = your real eye distance.");
    o.AddBool("View", "recon_history", "Gaps from the eye's own last frame", &rHist, "Areas the drawn eye cannot see are filled with real pixels from that eye's own last\npicture instead of guessed ones.");
    o.AddBool("View", "recon_lf_match", "Match each eye's own look", &rLf, "Keeps slow brightness and tint differences of each eye (fog, glare) from its own frame.");
    o.AddFloat("View", "recon_gap_detail", "Gap detail", &rGap, 0.0f, 1.0f, 0.05f, 2, "1 = sharp fill from the last frame, 0 = soft.");
    o.AddFloat("View", "recon_near_limit", "Close-object limit (m)", &rNear, 0.0f, 2.0f, 0.05f, 2, "Things nearer than this come out more gently in the rebuilt eye.");
    o.AddFloat("View", "recon_sharpen", "Sharpness of the rebuilt eye", &rSharp, 0.0f, 1.0f, 0.05f, 2, "Extra sharpening of the rebuilt eye only.");
    o.AddBool("View", "Window3D", "Play on a big 3D screen", &win3d, "The game in 3D on a screen in the room, like a 3D TV. Much faster than the full view:\nonly the screen is drawn. Head turns never move the camera. Works with native stereo,\nalternate eye and stereo reconstruction.");
    o.AddFloat("View", "Window3DDistance", "  screen distance (m)", &winD, 0.8f, 8.0f, 0.1f, 1, "How far away the screen stands.");
    o.AddFloat("View", "Window3DWidth", "  screen width (m)", &winW, 0.8f, 10.0f, 0.1f, 1, "Width of the screen; its height is 9/16 of it.");
    o.AddBool("View", "Window3DLean", "  Lean to look around", &winLean, "On: leaning in or to the side looks around the screen like a window. Head turns\nnever move the camera. Off: a fixed seat.");
    o.AddFloat("View", "WorldScale", "Your size in the world", &worldScale, 0.05f, 10.0f, 0.05f, 2,
        "1 = your real size. Higher values make you a giant: the world looks smaller, and depth and head movement are exaggerated.");
    o.AddBool("View", "HorizonLock", "Keep the horizon level", &horizon, "The game camera no longer tilts up and down; you look up and down with your head.");
    auto& rr = o.AddChoice("Picture", "RenderResolutionMode", "Resolution", &resStr, {"Game", "Auto"},
        "Size each eye is rendered at.\nGame window: the size of the game's window (as before).\nHeadset: the headset's own recommended size, whatever the monitor is - sharper, slower.");
    rr.choiceLabels = {"Game window", "Headset"};
    o.AddFloat("Picture", "RenderScale", "Resolution scale", &renderScale, 0.3f, 3.0f, 0.05f, 2,
        "Multiplies the Headset size. 1.0 = what the headset recommends. Lower it for more frames\nper second; it changes a moment after you stop. The game never renders wider than its own\nresolution setting: the line at the bottom says what it really renders.");
    o.AddChoice("Picture", "", "Rendered now", &actual, {""},
        "What the game really renders per eye. It never renders wider than the width of its own\nresolution setting: \"game limit\" means the scale asks for more than that. Raise the game's\nresolution (NVIDIA DSR / AMD VSR give sizes above the monitor's) or lower the scale.");
    o.AddFloat("Picture", "LumaSharpen", "Sharpness", &sharpen, 0.0f, 10.0f, 0.05f, 2,
        "Sharpens the headset picture (not the HUD). 0 = off, 0.65 = the usual setting, up to 10. Changes at once - use it to tell softness from other problems.");
    o.AddBool("Picture", "FoveatedDlss", "Foveated DLSS (faster)", &fovDlss,
        "DLSS only works on the centre of each eye; the edge is upscaled with a cheap\nfilter. Saves a large part of DLSS's cost at big render sizes. Needs DLSS on in the\ngame. DirectX 12 only.");
    o.AddFloat("Picture", "FoveatedDlssSize", "  size of the sharp centre", &fovSize, 0.30f, 1.00f, 0.05f, 2,
        "Size of the part DLSS still does, as a fraction of the eye picture's width and height.\nSmaller = faster, and the soft edge comes closer to where you look.");
    o.AddBool("Picture", "FoveatedDlssBorder", "  show its border", &fovBorder, "Draw a red frame around the sharp centre (for setting it up).");
    o.AddChoice("Picture", "DlssPreset", "DLSS model", &presetStr, {"Game", "E", "F", "J", "K", "L", "M"},
        "Which DLSS model the game's DLSS runs, whatever quality mode is set in the game.\nGame = the game's own choice (Quality -> K). E / F: older models. J / K: first\ntransformer models. L / M: newest (DLSS 4.5; M for Performance, L for Ultra\nPerformance by NVIDIA's own table). Needs a DLSS library that has the preset.\nWith foveated DLSS on it applies at once; otherwise when the game next sets DLSS\nup: change the DLSS quality in the game's menu once, or restart.");
    o.AddChoice("Picture", "FoveatedRendering", "Less detail at the edges", &fovStr, {"Off", "Mild", "Medium", "Strong"},
        "The edge of each eye is shaded with fewer pixels (variable rate shading).\nMild: half detail in the outer part only. Medium: half detail everywhere outside\nthe centre. Strong: as Medium, quarter detail at the very edge. DirectX 12 only.");
    o.AddFloat("Picture", "FoveatedRenderingCentre", "  size of the full-detail centre", &fovInner, 0.20f, 0.90f, 0.05f, 2,
        "How far from the middle of the eye picture full detail goes (0.5 = half way to the edge).");
    auto& rp = o.AddChoice("View", "Reprojection", "Head-motion correction", &reproj, {"Mod", "Runtime"},
        "Who moves each finished picture to where your head is when it is shown, so the view stays steady. Mod is recommended.");
    rp.choiceLabels = {"Mod (recommended)", "SteamVR / driver"};
    o.AddFloat("View", "PredictionFrames", "Head look-ahead (frames)", &pred, 0.0f, 5.0f, 0.25f, 2,
        "How far ahead the mod guesses where your head will be, in headset frames. Lower it if the view lags behind your head, raise it if it overshoots.");
    o.AddAction("View", "Re-centre (F9)", [] {}, "Makes where you are and where you look now the centre of the view.");
    o.AddBool("HUD", "recon_hud_split", "Reconstruction: HUD with its own depth", &rSplit, "The HUD is lifted off the picture and put back at its own depth in the rebuilt eye.");
    o.AddBool("HUD", "recon_ui_front", "Reconstruction: HUD in front of the scene", &rFront, "Brings the HUD forward when something in the scene is nearer than it.");
    o.AddFloat("HUD", "recon_hud_opacity", "Reconstruction: HUD opacity", &rHudOp, 0.2f, 1.0f, 0.05f, 2, "HUD opacity in both eyes. 1 = the game's own.");
    o.AddBool("HUD", "recon_flat_hud", "Reconstruction: flat HUD", &rFlat, "The HUD at the same place in both eyes (far away) instead of at its depth.");
    o.AddFloat("HUD", "recon_hud_depth_m", "Reconstruction: HUD depth (m)", &rHudD, 0.5f, 20.0f, 0.1f, 1, "How far away the HUD appears.");
    o.AddBool("HUD", "HudLayer", "HUD on its own panel", &hudLayer, "Show the game's HUD on a flat panel instead of inside the 3D image.\nApplies from the next frame.");
    o.AddFloat("HUD", "HudDistance", "HUD distance (m)", &hudDist, 0.3f, 10.0f, 0.05f, 2, "How far away the HUD panel is.");
    o.AddFloat("HUD", "HudWidth", "HUD width (m)", &hudW, 0.2f, 10.0f, 0.05f, 2, "Width of the HUD panel; its height follows the HUD's shape.");
    o.AddFloat("HUD", "HudOffsetY", "HUD height (m)", &hudY, -2.0f, 2.0f, 0.01f, 2, "Up (+) or down (-) from eye level.");
    o.AddBool("Aiming", "AimHud", "Far HUD while aiming (LT + RT)", &aimHud,
        "While LT and RT are held together (bow aim) the HUD panel moves out to the\ndistance below and grows with it, so it looks the same size: the crosshair\nthen sits at the target's depth instead of doubling in front of it.");
    o.AddFloat("Aiming", "AimHudDistance", "  its distance (m)", &aimDist, 1.0f, 50.0f, 0.5f, 1, "How far away the HUD panel is while aiming.");
    o.AddChoice("Aiming", "AimWith", "Aim with", &aimWith, {"Right stick", "Head"},
        "Right stick: the game's own aiming.\nHead: while LT and RT are held the arrow goes where you look. The view stays\nwith your head, the mod steers the game's camera there with the right stick\nthe game reads, and your own right stick turns the view. The crosshair shows\nwhere the camera really points.");
    o.AddChoice("Aiming", "AimSteer", "  head aim turns the camera by", &steer, {"Right stick", "Mouse"},
        "How the mod turns the game's camera to where you look.\nRight stick: for playing with a gamepad. Set the game's controller\nsensitivity to maximum so the camera can keep up with your head.\nMouse: only for playing with keyboard and mouse. With a gamepad the game\nputs the bow away as soon as it sees mouse movement.");
    auto& an = o.AddChoice("HUD", "HudAnchor", "HUD placement", &hudAnchor, {"World", "Head"}, "World: fixed in front of you (Recentre moves it). Head: follows your head.");
    an.choiceLabels = {"World (fixed)", "Head (follows)"};
    o.AddBool("HUD", "HudOnDesktop", "HUD on the monitor", &hudDesk, "Also draw the HUD over the image on the monitor.");
    o.AddAction("HUD", "Show / hide the HUD panel (F10)", [] {}, "Hides the HUD panel, or shows it again.");
    vrkit::menu::AddPlacementOptions(o, menuPl, "Menu panel");
    { const char* T = "Tests (only when asked)";
      o.AddChoice(T, "recon_infill_preset", "Recon: infill quality", &rPreset, {"performance", "balanced", "quality"}, "performance / balanced / quality.");
      o.AddInt(T, "recon_edge_guard", "Recon: infill edge guard", &rGuard, 0, 2, 1, "Pixels the fill keeps from the background's edge.");
      o.AddInt(T, "recon_gap_reach", "Recon: gap reach", &rReach, 8, 256, 8, "How far (pixels at 1920) a gap looks for the surface behind.");
      o.AddChoice(T, "recon_depth", "Recon: depth direction", &rDepth, {"auto", "game", "flip"}, "auto / game / flip.");
      o.AddBool(T, "recon_fast_footprint", "Recon: fast forward pass", &rFoot, "Adaptive footprint (about 40 % fewer writes).");
      o.AddFloat(T, "recon_align_h", "Recon: eye align sideways", &rAh, -2.0f, 2.0f, 0.05f, 2, "Degrees each eye's picture is moved.");
      o.AddFloat(T, "recon_align_v", "Recon: eye align up/down", &rAv, -2.0f, 2.0f, 0.05f, 2, "Degrees each eye's picture is moved.");
      o.AddInt(T, "recon_debug", "Recon: show hidden areas", &rDbg, 0, 2, 1, "1 tints the gaps (orange picture, blue history, red nothing); 2 grey picture + coloured HUD.");
      o.AddBool(T, "recon_classic", "Recon: old reconstruction", &rClassic, "The 0.6 centre view + invented infill."); }
    const char* T = "Tests (only when asked)";
    o.AddBool(T, "", "Head position in the game camera", &t1, "CameraPositionField. The game's camera object gets the head-tracked position,\nso everything it draws follows head movement. Off = 0.9.12 behaviour.");
    o.AddBool(T, "", "Camera position fix", &t2, "FixCameraPosition. The game's camera-position constant follows the head\n(lighting and shadows). Off = 0.9.8 behaviour.");
    o.AddBool(T, "", "Right eye: own camera position", &t3, "StereoPatchPosition.");
    o.AddBool(T, "", "Picture shape = headset view", &t4, "MatchWindowAspect.");
    o.AddBool(T, "", "Right eye: no shift of camera-relative rows", &t5, "StereoRelRowsPure.");
    o.AddBool(T, "", "Right eye: per-object matrices", &t6, "StereoPatchGroups.");
    o.AddBool(T, "", "Per-eye temporal history", &t7, "StereoHistory.");
    o.AddBool(T, "", "Right eye: reuse the shadow maps", &t8, "StereoSkipShadowLists.");
    o.AddBool("View", "CameraLockedFlat", "Flat screen for close-ups", &camLock,
        "The character creator films the character with a camera of its own through a long\nlens. In 3D that picture would hang in front of your face and ignore your head.\nOn: the mod notices that another camera than the world's draws the scene and\nshows it on the flat screen for as long as that lasts. Off: always 3D.");
    o.AddChoice("View", "FlatToggleCombo", "Flat / 3D switch buttons", &combo, {"Off", "L3 + LT", "L3 + Start", "R3 + Back"},
        "Hold this combo for a third of a second to switch between the flat screen\nand 3D, for screens that look wrong in 3D. Pick one you do not press by\naccident in fights, or Off.");
    o.AddBool(T, "PerEyeHistory", "Own shadow / lighting history per eye", &eyeHist, "Experimental, native mode, DirectX 12.");
    o.AddBool(T, "", "Right eye: prepare during the left eye", &t9, "StereoPatchEarly.");
    o.AddFloat(T, "", "Eye separation scale", &stereoUnits, 0.0f, 4.0f, 0.25f, 2, "StereoWorldUnitsPerMetre. 1 = real. 0 = both eyes identical (no depth).");
    o.AddFloat(T, "", "Culling margin", &cull, 0.0f, 2.0f, 0.1f, 1, "CullFovMargin. Keep at 1.0.");
    const char* D = "Report a problem";
    o.AddAction(D, "Record video", [] {}, "For problem reports. This panel closes, the headset picture is recorded with detailed\nlogging, then the panel opens again. Send the whole capture_... folder. Also: Ctrl+F12.");
    auto& l = o.AddChoice(D, "RecordCaptureSec", "Video length", &vidLen, {"30", "60", "90", "120"}, "How long 'Record video' records.");
    l.choiceLabels = {"30 seconds", "60 seconds", "90 seconds", "120 seconds"};
    o.AddAction(D, "Save the last 20 seconds", [] {}, "You just saw the problem and were not recording: saves what the headset showed until now\ninto a capture_..._replay folder. Also: Ctrl+F11.");
    o.AddInt(D, "StatsIntervalSec", "Log statistics every (s)", &stats, 0, 120, 5, "Seconds between performance lines in wwmvr.log (0 = off).");
    o.AddAction(D, "Save eye pictures (F11)", [] {}, "Writes both eye images and the HUD image into the mod folder\n(dumpNN_*.bmp). Use it while the picture is wrong.");
    o.AddAction(D, "Save pictures of this panel", [] {}, "Writes one picture per page of this panel, with the current settings, and\na copy of config.txt into recordings\\menus_<time> in the mod folder.");
    o.AddAction(D, "Open the log folder and quit the game", [] {}, "Ends the game immediately (no questions) and opens the folder with the mod's log and the\nrecordings in Windows Explorer, so you can send them. Take the headset off afterwards.");
    o.All()[0].needsRestart = false;
    for (auto& op : o.All()) if (op.key == "RenderResolutionMode") op.needsRestart = true;   // show a "restart" tag in the preview
}

ID3D11Device* g_dev; ID3D11DeviceContext* g_ctx; ID3D11Texture2D* g_staging;

// fake game picture behind the panel: dusk sky over green hills, so the panel's translucency shows
void Background(int x, int y, int W, int H, float* c) {
    const float v = y / (float)H, hill = 0.62f + 0.06f * sinf(x * 0.012f) + 0.03f * sinf(x * 0.041f);
    if (v < hill) { c[0] = 120 + 90 * v; c[1] = 135 + 60 * v; c[2] = 170 - 20 * v; }
    else { c[0] = 50 + 20 * sinf(x * 0.03f); c[1] = 85 + 15 * sinf(y * 0.05f); c[2] = 55; }
}

bool Save(const std::string& path) {
    const unsigned W = vrkit::menu::Width(), H = vrkit::menu::Height();
    g_ctx->CopyResource(g_staging, vrkit::menu::Texture());
    D3D11_MAPPED_SUBRESOURCE m; if (FAILED(g_ctx->Map(g_staging, 0, D3D11_MAP_READ, 0, &m))) return false;
    std::vector<unsigned char> px(W * H * 3);
    for (unsigned y = 0; y < H; ++y) for (unsigned x = 0; x < W; ++x) {
        const unsigned char* s = (const unsigned char*)m.pData + y * m.RowPitch + x * 4;
        float bg[3]; Background(x, y, W, H, bg); const float a = s[3] / 255.f;
        unsigned char* d = &px[((H - 1 - y) * W + x) * 3];
        for (int c = 0; c < 3; ++c) { float v = s[c] + bg[c] * (1 - a); d[2 - c] = (unsigned char)(v > 255 ? 255 : v); }   // premultiplied over
    }
    g_ctx->Unmap(g_staging, 0);
    FILE* f = fopen(path.c_str(), "wb"); if (!f) return false;
    const unsigned size = 54 + W * H * 3;
    unsigned char hd[54] = { 'B', 'M' };
    auto u32 = [&](int o, unsigned v) { memcpy(hd + o, &v, 4); };
    u32(2, size); u32(10, 54); u32(14, 40); u32(18, W); u32(22, H); hd[26] = 1; hd[28] = 24; u32(34, W * H * 3);
    fwrite(hd, 1, 54, f); fwrite(px.data(), 1, px.size(), f); fclose(f);
    printf("wrote %s\n", path.c_str());
    return true;
}
void Shot(const std::string& dir, const char* name, int page, int sel) {
    vrkit::menu::SetOpen(true);
    vrkit::menu::core::SetCursor(page, sel);
    vrkit::menu::Update(); vrkit::menu::Update();
    Save(dir + "\\" + name + ".bmp");
}
} // namespace

int main(int argc, char** argv) {
    std::string dir = argc > 1 ? argv[1] : ".";
    MH_Initialize();
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx))) { printf("no device\n"); return 1; }
    Register();
    vrkit::menu::Settings s;
    s.title = "Where Winds Meet VR";
    s.statusLine = [] { return std::string("Reconstruction | 72 fps | 2016x2240 per eye"); };
    s.skin = argc > 2 ? atoi(argv[2]) : 1;
    s.fontBody = { so6vr::g_fontAlegreyaRegular, so6vr::g_fontAlegreyaRegularSize };
    s.fontItalic = { so6vr::g_fontAlegreyaItalic, so6vr::g_fontAlegreyaItalicSize };
    s.fontTitle = { so6vr::g_fontAlegreyaMedium, so6vr::g_fontAlegreyaMediumSize };
    so6vr::menulook::Apply(vrkit::Options::Get(), s);
    if (!vrkit::menu::Init(g_dev, g_ctx, s)) { printf("menu init failed\n"); return 1; }
    D3D11_TEXTURE2D_DESC d; vrkit::menu::Texture()->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    g_dev->CreateTexture2D(&d, nullptr, &g_staging);
    namespace mc = vrkit::menu::core;
    auto pages = vrkit::Options::Get().Pages();
    for (int p = 0; p < (int)pages.size(); ++p) {
        std::string nm = pages[p]; for (auto& c : nm) if (!isalnum((unsigned char)c)) c = '_';
        char fn[96]; snprintf(fn, sizeof fn, "page%02d_%s", p + 1, nm.c_str());
        Shot(dir, fn, p, 0);
    }
    {   // D-pad on the 3D mode buttons (chosen = Recon, bottom right): left, up, A
        vrkit::menu::SetOpen(true); mc::SetCursor(0, 0);
        mc::PressForTest(vrkit::input::Left); vrkit::menu::Update(); vrkit::menu::Update(); Save(dir + "/grid_left.bmp");
        printf("mode after left (must still be Recon): %s\n", modeStr.c_str());
        mc::PressForTest(vrkit::input::Up); vrkit::menu::Update(); vrkit::menu::Update(); Save(dir + "/grid_left_up.bmp");
        mc::PressForTest(vrkit::input::Accept); vrkit::menu::Update(); vrkit::menu::Update(); Save(dir + "/grid_pick_flat.bmp");
        printf("mode after A: %s\n", modeStr.c_str());
        mc::PressForTest(vrkit::input::Down); mc::PressForTest(vrkit::input::Right); mc::PressForTest(vrkit::input::Accept);
        printf("mode after down, right, A: %s\n", modeStr.c_str());
        mc::PressForTest(vrkit::input::Down); int pg, sl; mc::GetCursor(pg, sl); printf("down past the grid -> row %d\n", sl);
        vrkit::menu::Update(); vrkit::menu::Update(); Save(dir + "/steps_01.bmp");
        for (int i = 2; i <= 9; ++i) { mc::PressForTest(vrkit::input::Down); vrkit::menu::Update(); vrkit::menu::Update(); char f[64]; snprintf(f, sizeof f, "/steps_%02d.bmp", i); Save(dir + f); }
        for (int i = 1; i <= 3; ++i) { mc::PressForTest(vrkit::input::Up); vrkit::menu::Update(); vrkit::menu::Update(); char f[64]; snprintf(f, sizeof f, "/steps_up%d.bmp", i); Save(dir + f); }
    }
    Shot(dir, "view_scrolled_screen", 0, 13);   // the 3D screen rows
    Shot(dir, "sel_number", 0, 1);      // value bar
    Shot(dir, "sel_bool", 0, 2);        // On/Off
    Shot(dir, "sel_choice", 0, 3);      // choice with dots
    Shot(dir, "sel_action", 0, 5);      // action
    Shot(dir, "sel_info", 1, 2);        // read-only line
    Shot(dir, "sel_sub", 1, 5);         // indented sub-setting, long help
    Shot(dir, "sel_longhelp", 1, 7);    // DLSS model: the longest help
    Shot(dir, "sel_restart", 1, 0);
    { int tp = -1; for (int p = 0; p < (int)pages.size(); ++p) if (pages[p].rfind("Tests", 0) == 0) tp = p; if (tp >= 0) Shot(dir, "scroll_tests", tp, 11); }
    mc::SetBanner("WARNING: Hardware-accelerated GPU scheduling (HAGS) is detected as ENABLED in Windows. It has caused problems with stereoscopy (no 3D depth) and HUD visibility, and should be turned off if you see such issues: Windows Settings > System > Display > Graphics > Default graphics settings, then restart the PC.");
    Shot(dir, "banner", 0, 0);
    mc::SetBanner(nullptr);
    vrkit::menu::SetOpen(false);
    mc::SetNotice("Log in on the desktop\nThe game's login window is open on your monitor.\nIt is not visible in the headset.\nSteamVR dashboard > Desktop shows it without taking the headset off.");
    vrkit::menu::Update(); vrkit::menu::Update();
    Save(dir + "\\notice.bmp");
    return 0;
}
