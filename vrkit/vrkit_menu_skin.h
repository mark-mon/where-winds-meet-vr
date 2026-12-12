// vrkit - painted skin for the settings menu ("ink and paper", made for Where Winds Meet): a night-ink panel with a
// gold fret-cornered frame, a cinnabar seal by the title, the pages listed down the left above ink-wash mountains, the
// rows on the right - the selected one laid on a strip of xuan paper with a small seal -, jade On/Off switches, gold
// value bars, the help text under the rows and controller-button hints along the bottom. Colours come from a Theme
// (vrkit_menu_theme.h), the lettering from up to three fonts. Platform independent (ImGui draw lists only), so it can
// be previewed off the game (tools/panel_preview).
#pragma once
#include <string>
#include <vector>
#include "imgui.h"
#include "vrkit_menu_theme.h"

namespace vrkit { namespace menu { namespace skin {

enum RowType { RowBool, RowNumber, RowChoice, RowAction };
struct Row {
    std::string label, value;   // a label starting with spaces is a sub-setting of the row above (drawn indented)
    RowType type = RowChoice;
    bool on = false;            // RowBool
    float frac = -1.f;          // RowNumber: position between min and max (0..1)
    bool restart = false;
    int choiceIndex = -1, choiceCount = 0;   // RowChoice: which of how many (count <= 1 = a read-only line)
    std::string help;           // explanation: its first sentence under the row, all of it under the selected row
    std::string group;          // sub-heading above the first row of a run with the same group
    bool segmented = false;     // RowChoice: a grid of buttons (choiceLabels, choiceNotes) under the label
    std::vector<std::string> choiceLabels, choiceNotes;
    int focusIndex = -1;        // segmented: the button the D-pad highlight is on (-1 = the chosen one)
};
struct Model {
    float W = 1440, H = 1440, fontPx = 36, alpha = 0.94f;
    std::string title, status, help, key;   // status: chips separated by '|'; help: unused (each row has its own)
    std::string eyebrow;                    // small spaced capitals above the title ("" = the title + " - VR settings")
    std::string pageNote;                   // one line under the page heading
    std::vector<std::string> pages; int page = 0;
    std::vector<Row> rows; int sel = 0;
    Theme theme;
};
struct Fonts { ImFont* body = nullptr; ImFont* italic = nullptr; ImFont* title = nullptr; };

void Draw(ImDrawList* dl, const Model& m, const Fonts& f);
// A notice while the menu is closed: a card in the middle of the otherwise transparent panel. First line = heading.
void DrawNotice(ImDrawList* dl, float W, float H, float fontPx, const Theme& t, const std::string& text, const Fonts& f);
// A warning band across the header (drawn over a finished frame).
void DrawBanner(ImDrawList* dl, float W, float H, float fontPx, const Theme& t, const std::string& text, const Fonts& f);

} } }
