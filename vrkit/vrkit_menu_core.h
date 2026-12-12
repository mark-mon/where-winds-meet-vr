// vrkit - renderer-independent part of the in-game settings menu (used by the D3D11 and D3D9 backends).
// Owns the ImGui context, input handling (open/close, navigation) and the menu layout. A backend creates its
// device objects, calls InitImGui once, and each frame: UpdateInput(); if open: <backend>_NewFrame(), BuildFrame(),
// then renders ImGui::GetDrawData().
#pragma once
#include <string>
#include <functional>
#include <utility>
#include <vector>
#include "vrkit_input.h"
#include "vrkit_menu_theme.h"

namespace vrkit { namespace menu {

struct Settings {
    std::string title = "VR mod";
    unsigned texW = 1280, texH = 960;   // menu size (layout units = texture pixels for D3D11)
    float fontPx = 34.f;                // text size in layout units
    float fontOversample = 1.f;         // D3D9 backend: rasterise the font this much larger (the menu is scaled up when drawn)
    float backgroundAlpha = 0.97f;      // panel opacity (1 = nothing behind the menu shows through)
    std::wstring configPath;            // where Options::Save writes on close (empty: not saved)
    std::function<std::string()> statusLine;   // optional line under the title (fps, version...); painted skin: chips split at '|'
    std::vector<std::pair<std::string, std::string>> pageNotes;   // painted skin: page name -> one line under its heading
    std::string eyebrow;                // painted skin: small capitals above the title
    // Look. skin 0 = plain (rounded blue-grey panel, a Windows UI font). skin 1 = painted (vrkit_menu_skin) in the
    // colours of `theme`: make it look like the game's own interface. Optional TrueType data for the painted skin
    // (kept alive by the caller; the italic and title faces fall back to the body face, the body to Segoe UI).
    int skin = 0;
    Theme theme;
    struct FontData { const void* data = nullptr; int size = 0; };
    FontData fontBody, fontItalic, fontTitle;
    input::Settings input;
};

namespace core {
bool InitImGui(const Settings& s);    // ImGui context, font, style (also configures + hooks input)
void ShutdownImGui();
const Settings& Get();
// Poll input, handle open/close and navigation. Returns true while the menu is open.
bool UpdateInput();
// Build this frame's menu (ImGui::NewFrame ... ImGui::Render). Call after the backend's NewFrame.
void BuildFrame();
// A notice shown on the panel while the menu is closed (nullptr or "" = none). First line = heading, further lines
// (separated by \n) = body. It takes no input and does not block the game's.
void SetNotice(const char* text);
// A red warning across the top of the first page while the menu is open (nullptr or "" = none).
void SetBanner(const char* text);
bool HasNotice();
bool IsOpen();
void SetOpen(bool open);
// Cursor (page, selected row) - for walking through all pages, e.g. to write pictures of them.
int PageCount();
int PageRows(int page);
void GetCursor(int& page, int& sel);
void SetCursor(int page, int sel);
// Press menu buttons (input::Up / Down / Left / Right / Accept ...) as if from the pad - for offline previews and tests.
void PressForTest(uint32_t buttons);
} // namespace core

} } // namespace vrkit::menu
