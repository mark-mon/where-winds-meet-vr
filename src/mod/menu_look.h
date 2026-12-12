// Look of the in-headset settings panel (painted skin) - shared by menu_options.cpp and tools/panel_preview so the
// preview shows exactly what the headset shows. 2026-12-06 (JJ: "a bit small", "more consistent with our Assassin's
// Creed mods", "a little bit bland"): a square panel like the AC mods' (0.85 m wide by default, MenuWidth), numbered
// sections with a line about each, sub-headings inside a page, the 3D mode as a grid of buttons.
#pragma once
#include <string>
#include <vector>
#include "vrkit_options.h"
#include "vrkit_menu_core.h"

namespace so6vr { namespace menulook {

inline bool StartsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

// Sub-headings by config key / label; a row left without one takes the heading of the row above it on its page.
inline void ApplyGroups(vrkit::Options& o) {
    for (auto& op : o.All()) {
        const std::string& k = op.key; const std::string& p = op.page;
        if (p == "View") {
            if (StartsWith(k, "recon_")) op.group = "Stereo reconstruction";
            else if (StartsWith(k, "Window3D")) op.group = "Big 3D screen";
            else if (k == "WorldScale" || k == "HorizonLock" || k == "Reprojection" || k == "PredictionFrames" || k == "CameraLockedFlat" ||
                     k == "FlatToggleCombo" || StartsWith(op.label, "Re-centre")) op.group = "Head and comfort";
        } else if (p == "Picture") {
            if (StartsWith(k, "FoveatedDlss") || k == "DlssPreset") op.group = "DLSS";
            else if (StartsWith(k, "FoveatedRendering") || k == "Foveation" || StartsWith(k, "Foveation")) op.group = "Speed";
            else op.group = "Resolution and sharpness";
        } else if (p == "HUD") {
            op.group = StartsWith(k, "recon_") ? "Stereo reconstruction" : "HUD panel";
        } else if (StartsWith(p, "Tests")) {
            op.group = StartsWith(k, "recon_") ? "Stereo reconstruction" :
                       (StartsWith(k, "FastAer") || k == "FrameCap" || k == "DlssPerEye") ? "Stereo rebuild and alternate eye" : "Native stereo";
        }
    }
    std::string page, last;
    for (auto& op : o.All()) {
        if (op.page != page) { page = op.page; last.clear(); }
        if (op.group.empty()) op.group = last; else last = op.group;
    }
}

// The 3D mode as four buttons, each with a line saying what it costs / gives.
inline void ApplyModeButtons(vrkit::Options& o) {
    for (auto& op : o.All()) if (op.key == "RenderMode") {
        op.segmented = true;
        op.choiceLabels.clear(); op.choiceNotes.clear();
        for (auto& c : op.choices) {
            if (c == "Flat") { op.choiceLabels.push_back("Flat screen"); op.choiceNotes.push_back("a big screen in front of you"); }
            else if (c == "Mono") { op.choiceLabels.push_back("Mono"); op.choiceNotes.push_back("head-tracked, no depth"); }
            else if (c == "Native") { op.choiceLabels.push_back("Native stereo"); op.choiceNotes.push_back("both eyes drawn, every pixel real"); }
            else if (c == "AFR") { op.choiceLabels.push_back("Alternate eye"); op.choiceNotes.push_back("one eye per frame, faster"); }
            else if (c == "FastAER") { op.choiceLabels.push_back("Stereo rebuild"); op.choiceNotes.push_back("one drawn, one rebuilt, faster"); }
            else if (c == "Recon") { op.choiceLabels.push_back("Stereo reconstruction"); op.choiceNotes.push_back("one drawn, one rebuilt (DLSS on)"); }
            else { op.choiceLabels.push_back(c); op.choiceNotes.push_back(""); }
        }
    }
}

inline void ApplySettings(vrkit::menu::Settings& s) {
    s.texW = s.texH = 1440; s.fontPx = 36.f;
    // colours (JJ 2026-12-06: not red - the game's own menus are white on black): ink-black panel, warm off-white lines and
    // lettering, the selected page box and the chosen button a sheet of white paper with ink letters, the selected row a
    // faint white tint, a white seal with ink letters; ink-wash mountains, brushed rules and a faint ensō
    vrkit::menu::Theme& t = s.theme;
    t.panel = 0x0F1012; t.panelLift = 0x26272B; t.panelShade = 0x040405;
    t.title = 0xF4F1EA; t.text = 0xE2DED6; t.dim = 0x9C988F; t.faint = 0x5C5A55; t.help = 0xCFCAC0;
    t.accent = 0xD9D3C7; t.accentDeep = 0x77736C;
    t.selected = 0xECE8E0; t.selectedText = 0x141518;
    t.tag = 0xEAE5DA; t.sealInk = 0x141518;
    t.card = 0xF1EDE5; t.cardMix = 0.11f; t.tileMix = 0.93f;
    t.jade = 0xD9D3C7; t.jadeDeep = 0x77736C; t.mist = 0x8F8D88;
    t.keyBox = 0x1E1F22; t.keyText = 0xF4F1EA;
    s.eyebrow = "Where Winds Meet  \xC2\xB7  VR settings";
    s.pageNotes = {
        {"View", "3D, the big screen, and where straight ahead is."},
        {"Picture", "Sharpness, resolution and frame rate."},
        {"HUD", "Where the game's HUD sits and how it looks."},
        {"Aiming", "The bow: aiming with your head, the far HUD."},
        {"Menu panel", "Where this panel floats."},
        {"Tests (only when asked)", "Switches for hunting a problem. Only change these when Claude asks."},
        {"Report a problem", "Videos, pictures and logs for a problem report."},
    };
}

inline void Apply(vrkit::Options& o, vrkit::menu::Settings& s) { ApplyGroups(o); ApplyModeButtons(o); ApplySettings(s); }

} }
