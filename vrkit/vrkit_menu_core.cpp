#include <string>
#include "vrkit_menu_core.h"
#include "vrkit_options.h"
#include <windows.h>
#include <vector>
#include <algorithm>
#include "imgui.h"
#include "vrkit_menu_skin.h"

namespace vrkit { namespace menu { namespace core {

namespace {
Settings g_s;
ImGuiContext* g_im = nullptr;
bool g_open = false;
int g_page = 0, g_sel = 0;
LARGE_INTEGER g_qpf, g_last;
skin::Fonts g_skinFonts;

std::vector<int> PageItems(int page) {
    auto& opts = Options::Get().All();
    auto pages = Options::Get().Pages();
    std::vector<int> r;
    if (pages.empty()) return r;
    page = (std::min)(page, (int)pages.size() - 1);
    for (int k = 0; k < (int)opts.size(); ++k)
        if (opts[k].page == pages[page] && (!opts[k].visible || opts[k].visible())) r.push_back(k);
    return r;
}

int g_segOpt = -1, g_segFocus = -1;   // the button grid the highlight is in, and which button

void Close() {
    g_open = false;
    input::SetBlocking(false);
    if (Options::Get().Dirty() && !g_s.configPath.empty()) {
        if (Options::Get().Save(g_s.configPath)) Log("vrkit: settings saved");
    }
}

void Navigate(uint32_t b) {
    auto pages = Options::Get().Pages();
    if (pages.empty()) return;
    if (b & input::PagePrev) { g_page = (g_page + (int)pages.size() - 1) % (int)pages.size(); g_sel = 0; g_segFocus = -1; }
    if (b & input::PageNext) { g_page = (g_page + 1) % (int)pages.size(); g_sel = 0; g_segFocus = -1; }
    auto items = PageItems(g_page);
    if (items.empty()) return;
    int n = (int)items.size();
    g_sel = (std::min)(g_sel, n - 1);
    // A choice shown as a button grid (2 columns, Option::segmented): the D-pad moves a highlight over the buttons, A picks
    // the highlighted one, up / down past the grid's edge goes to the setting above / below. Nothing changes while the
    // highlight moves (JJ 2026-12-06: cycling the 3D modes with A was unintuitive; passing a mode must not switch to it).
    {
        Option& o = Options::Get().All()[items[g_sel]];
        if (o.segmented && o.type == OptType::Choice && !o.choices.empty()) {
            const int cn = (int)o.choices.size();
            int cur = 0; for (int k = 0; k < cn; ++k) if (o.s && o.choices[k] == *o.s) cur = k;
            if (g_segOpt != items[g_sel] || g_segFocus < 0 || g_segFocus >= cn) { g_segOpt = items[g_sel]; g_segFocus = cur; }
            bool used = false;
            if ((b & input::Up) && g_segFocus >= 2) { g_segFocus -= 2; used = true; }
            else if ((b & input::Down) && g_segFocus + 2 < cn) { g_segFocus += 2; used = true; }
            if ((b & input::Left) && (g_segFocus % 2) == 1) { g_segFocus -= 1; used = true; }
            if ((b & input::Right) && (g_segFocus % 2) == 0 && g_segFocus + 1 < cn) { g_segFocus += 1; used = true; }
            if (b & input::Accept) { if (g_segFocus != cur) Options::Get().Step(o, g_segFocus - cur); used = true; }
            if (b & input::Reset) { Options::Get().Reset(o); g_segFocus = -1; used = true; }
            if (used || (b & (input::Left | input::Right))) return;
        }
    }
    if (b & input::Up) g_sel = (g_sel + n - 1) % n;
    if (b & input::Down) g_sel = (g_sel + 1) % n;
    g_sel = (std::min)(g_sel, n - 1);
    Option& o = Options::Get().All()[items[g_sel]];
    if (o.segmented && o.type == OptType::Choice && (b & (input::Up | input::Down))) {   // entering a grid: the highlight starts on the chosen
        g_segOpt = items[g_sel]; g_segFocus = 0;                                         // button (from below: on its bottom row)
        for (int k = 0; k < (int)o.choices.size(); ++k) if (o.s && o.choices[k] == *o.s) g_segFocus = k;
        return;
    }
    if (b & input::Left) Options::Get().Step(o, -1);
    if (b & input::Right) Options::Get().Step(o, +1);
    if (b & input::Accept) Options::Get().Activate(o);
    if (b & input::Reset) Options::Get().Reset(o);
}
} // namespace

bool InitImGui(const Settings& s) {
    if (g_im) return true;
    g_s = s;
    input::Configure(s.input);
    input::InstallHooks();
    IMGUI_CHECKVERSION();
    g_im = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_im);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; io.LogFilename = nullptr;
    io.DisplaySize = ImVec2((float)s.texW, (float)s.texH);
    // a clear UI font from Windows at the requested size; ImGui's built-in font as fallback
    float os = s.fontOversample > 0 ? s.fontOversample : 1.f;
    ImFont* f = nullptr;
    g_skinFonts = skin::Fonts();
    if (s.skin == 1) {
        auto add = [&](const Settings::FontData& d, float px) -> ImFont* {
            if (!d.data || d.size <= 0) return nullptr;
            ImFontConfig fc; fc.FontDataOwnedByAtlas = false; fc.OversampleH = 2; fc.OversampleV = 2;
            return io.Fonts->AddFontFromMemoryTTF(const_cast<void*>(d.data), d.size, px * os, &fc);
        };
        f = g_skinFonts.body = add(s.fontBody, s.fontPx);
        g_skinFonts.italic = add(s.fontItalic, s.fontPx);
        g_skinFonts.title = add(s.fontTitle.data ? s.fontTitle : s.fontBody, s.fontPx * s.theme.titleScale);
    }
    wchar_t win[MAX_PATH]; char path[MAX_PATH * 2];
    if (!f && GetWindowsDirectoryW(win, MAX_PATH)) {
        for (const wchar_t* name : { L"\\Fonts\\segoeui.ttf", L"\\Fonts\\arial.ttf" }) {
            std::wstring p = std::wstring(win) + name;
            WideCharToMultiByte(CP_UTF8, 0, p.c_str(), -1, path, sizeof(path), nullptr, nullptr);
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES && (f = io.Fonts->AddFontFromFileTTF(path, s.fontPx * os))) break;
        }
    }
    if (!f) { ImFontConfig fc; fc.SizePixels = s.fontPx * os; f = io.Fonts->AddFontDefault(&fc); }
    if (!g_skinFonts.body) g_skinFonts.body = f;
    io.FontGlobalScale = 1.f / os;
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 14.f; st.WindowBorderSize = 0.f; st.WindowPadding = ImVec2(0, 0);
    st.Colors[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.08f, 0.11f, s.backgroundAlpha);
    if (s.skin == 1) { st.WindowRounding = 0.f; st.Colors[ImGuiCol_WindowBg] = ImVec4(0, 0, 0, 0); }   // the skin paints the panel
    QueryPerformanceFrequency(&g_qpf); QueryPerformanceCounter(&g_last);
    return true;
}

void ShutdownImGui() {
    if (g_im) { ImGui::DestroyContext(g_im); g_im = nullptr; }
    g_open = false;
}

const Settings& Get() { return g_s; }

bool UpdateInput() {
    if (!g_im) return false;
    static int rehook = 0;
    if ((++rehook % 300) == 1) input::InstallHooks();   // the game may load XInput late
    uint32_t b = input::Poll();
    if (b & input::Toggle) { if (g_open) Close(); else { g_open = true; input::SetBlocking(true); } b &= ~input::Toggle; }
    else if (g_open && (b & input::Back)) { Close(); return false; }
    if (!g_open) return false;
    Navigate(b);
    ImGui::SetCurrentContext(g_im);
    return true;
}

static std::string g_notice;
static std::string g_banner;
void SetBanner(const char* text) { g_banner = text ? text : ""; }
// drawn last, over the title line of the first page: it has to be seen before anything else
static void DrawBanner(ImDrawList* dl, float W, float H, float pad) {
    if (g_banner.empty() || g_page != 0) return;
    ImFont* font = ImGui::GetFont(); const float px = g_s.fontPx * 0.68f, wrap = W - pad * 2.4f;
    const ImVec2 sz = font->CalcTextSizeA(px, 1e9f, wrap, g_banner.c_str());
    const float x0 = pad * 0.6f, y0 = pad * 0.3f, x1 = W - pad * 0.6f; float y1 = y0 + sz.y + px * 0.7f; if (y1 < H * 0.102f) y1 = H * 0.102f;   // the whole title line, down to its divider
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(176, 22, 22, 250), g_s.fontPx * 0.3f);
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(255, 120, 120, 255), g_s.fontPx * 0.3f, 0, 2.0f);
    dl->AddText(font, px, ImVec2(pad * 1.2f, y0 + (y1 - y0 - sz.y) * 0.5f), IM_COL32(255, 255, 255, 255), g_banner.c_str(), nullptr, wrap);
}
void SetNotice(const char* text) { g_notice = text ? text : ""; }
bool HasNotice() { return !g_notice.empty(); }

void BuildFrame() {
    ImGui::SetCurrentContext(g_im);
    ImGuiIO& io = ImGui::GetIO();
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    io.DeltaTime = (std::max)(0.001f, (float)(now.QuadPart - g_last.QuadPart) / (float)g_qpf.QuadPart); g_last = now;
    io.DisplaySize = ImVec2((float)g_s.texW, (float)g_s.texH);
    ImGui::NewFrame();
    const float W = (float)g_s.texW, H = (float)g_s.texH, pad = g_s.fontPx * 0.6f;
    ImGui::SetNextWindowPos(ImVec2(0, 0)); ImGui::SetNextWindowSize(ImVec2(W, H));
    ImGui::Begin("##vrkit", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar);
    const ImU32 cText = IM_COL32(235, 238, 245, 255), cDim = IM_COL32(150, 158, 175, 255), cAcc = IM_COL32(110, 180, 255, 255),
                cSel = IM_COL32(60, 90, 140, 255), cWarn = IM_COL32(255, 190, 90, 255);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!g_open && !g_notice.empty() && g_s.skin == 1) {
        skin::DrawNotice(dl, W, H, g_s.fontPx, g_s.theme, g_notice, g_skinFonts);
        ImGui::End();
        ImGui::Render();
        return;
    }
    if (!g_open && !g_notice.empty()) {
        // notice: a box in the middle of the (otherwise transparent) panel
        ImFont* font = ImGui::GetFont(); const float hPx = g_s.fontPx * 1.5f, bPx = g_s.fontPx * 1.05f, gap = g_s.fontPx * 0.45f;
        std::vector<std::string> lines; { size_t a0 = 0; while (true) { size_t e = g_notice.find('\n', a0); lines.push_back(g_notice.substr(a0, e == std::string::npos ? e : e - a0)); if (e == std::string::npos) break; a0 = e + 1; } }
        float wMax = 0, hSum = 0;
        for (size_t i = 0; i < lines.size(); ++i) { const float px = i ? bPx : hPx; const ImVec2 sz = font->CalcTextSizeA(px, 1e9f, 0.0f, lines[i].c_str()); if (sz.x > wMax) wMax = sz.x; hSum += px + (i ? gap : gap * 2); }
        const float bw = (std::min)(W - pad * 2, wMax + pad * 4), bh = hSum + pad * 3, x0 = (W - bw) * 0.5f, y0 = (H - bh) * 0.5f;
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + bw, y0 + bh), IM_COL32(16, 20, 30, 235), g_s.fontPx * 0.6f);
        dl->AddRect(ImVec2(x0, y0), ImVec2(x0 + bw, y0 + bh), cWarn, g_s.fontPx * 0.6f, 0, 3.0f);
        float yy = y0 + pad * 1.5f;
        for (size_t i = 0; i < lines.size(); ++i) { const float px = i ? bPx : hPx; const ImVec2 sz = font->CalcTextSizeA(px, 1e9f, 0.0f, lines[i].c_str());
            dl->AddText(font, px, ImVec2((W - sz.x) * 0.5f, yy), i ? cText : cWarn, lines[i].c_str()); yy += px + (i ? gap : gap * 2); }
        ImGui::End();
        ImGui::Render();
        return;
    }
    if (g_s.skin == 1) {
        skin::Model m; m.W = W; m.H = H; m.fontPx = g_s.fontPx; m.alpha = g_s.backgroundAlpha; m.theme = g_s.theme;
        m.title = g_s.title; if (g_s.statusLine) m.status = g_s.statusLine(); m.eyebrow = g_s.eyebrow;
        m.pages = Options::Get().Pages(); m.page = g_page;
        if (g_page < (int)m.pages.size()) for (auto& pn : g_s.pageNotes) if (pn.first == m.pages[g_page]) m.pageNote = pn.second;
        auto its = PageItems(g_page); auto& all = Options::Get().All();
        m.sel = its.empty() ? 0 : (std::min)(g_sel, (int)its.size() - 1);
        for (int k : its) {
            const Option& o = all[k]; skin::Row r;
            r.label = o.label; r.value = Options::Get().DisplayText(o); r.restart = o.needsRestart;
            r.help = o.help; r.group = o.group; r.segmented = o.segmented && o.type == OptType::Choice;
            if (r.segmented) { for (size_t c = 0; c < o.choices.size(); ++c) r.choiceLabels.push_back(c < o.choiceLabels.size() ? o.choiceLabels[c] : o.choices[c]); r.choiceNotes = o.choiceNotes;
                r.focusIndex = (g_segOpt == k && g_segFocus >= 0) ? g_segFocus : -1; }
            switch (o.type) {
            case OptType::Bool: r.type = skin::RowBool; r.on = o.b && *o.b; break;
            case OptType::Int: case OptType::Float: {
                r.type = skin::RowNumber;
                float v = o.type == OptType::Int ? (o.i ? (float)*o.i : 0.f) : (o.f ? *o.f : 0.f);
                r.frac = o.maxV > o.minV ? (v - o.minV) / (o.maxV - o.minV) : -1.f; break; }
            case OptType::Action: r.type = skin::RowAction; break;
            default: {
                r.type = skin::RowChoice;
                r.choiceCount = (int)o.choices.size();
                if (o.s) for (int c = 0; c < r.choiceCount; ++c) if (o.choices[c] == *o.s) r.choiceIndex = c;
                if (r.choiceCount == 1 && o.choices[0].empty()) r.choiceCount = 0;   // a read-only line
                break; }
            }
            m.rows.push_back(std::move(r));
        }
        if (!its.empty()) { const Option& o = all[its[m.sel]]; m.help = o.help; m.key = o.key; }
        skin::Draw(dl, m, g_skinFonts);
        if (!g_banner.empty() && g_page == 0) skin::DrawBanner(dl, W, H, g_s.fontPx, g_s.theme, g_banner, g_skinFonts);
        ImGui::End();
        ImGui::Render();
        return;
    }
    float y = pad;
    // title + status
    dl->AddText(ImVec2(pad, y), cText, g_s.title.c_str());
    if (g_s.statusLine) { std::string st = g_s.statusLine(); ImVec2 ts = ImGui::CalcTextSize(st.c_str()); dl->AddText(ImVec2(W - pad - ts.x, y), cDim, st.c_str()); }
    y += g_s.fontPx * 1.4f;
    // page tabs
    auto pages = Options::Get().Pages();
    float x = pad;
    for (int p = 0; p < (int)pages.size(); ++p) {
        ImVec2 ts = ImGui::CalcTextSize(pages[p].c_str());
        if (p == g_page) dl->AddRectFilled(ImVec2(x - 8, y - 4), ImVec2(x + ts.x + 8, y + ts.y + 4), cSel, 6.f);
        dl->AddText(ImVec2(x, y), p == g_page ? cText : cDim, pages[p].c_str());
        x += ts.x + 28;
    }
    y += g_s.fontPx * 1.5f;
    dl->AddLine(ImVec2(pad, y - 8), ImVec2(W - pad, y - 8), cDim, 2.f);
    // rows (scrolled so the selection stays visible)
    auto items = PageItems(g_page);
    float rowH = g_s.fontPx * 1.35f, listTop = y, listBottom = H - g_s.fontPx * 5.2f;
    int visibleRows = (std::max)(1, (int)((listBottom - listTop) / rowH));
    int first = (std::max)(0, (std::min)(g_sel - visibleRows / 2, (int)items.size() - visibleRows));
    auto& opts = Options::Get().All();
    for (int r = first; r < (int)items.size() && r < first + visibleRows; ++r) {
        Option& o = opts[items[r]];
        float ry = listTop + (r - first) * rowH;
        if (r == g_sel) dl->AddRectFilled(ImVec2(pad * 0.5f, ry - 4), ImVec2(W - pad * 0.5f, ry + rowH - 6), cSel, 6.f);
        dl->AddText(ImVec2(pad, ry), cText, o.label.c_str());
        std::string v = Options::Get().DisplayText(o);
        bool adjustable = o.type != OptType::Action;
        std::string shown = o.type == OptType::Action ? "[ run ]" : (r == g_sel && adjustable ? "<  " + v + "  >" : v);
        ImVec2 vs = ImGui::CalcTextSize(shown.c_str());
        float vx = W - pad - vs.x;
        if (o.needsRestart) {
            const char* rs = "restart";
            ImVec2 rsz = ImGui::CalcTextSize(rs);
            dl->AddText(ImVec2(vx - rsz.x - 24, ry), cWarn, rs);
        }
        dl->AddText(ImVec2(vx, ry), r == g_sel ? cAcc : cText, shown.c_str());
    }
    if (items.empty()) dl->AddText(ImVec2(pad, listTop), cDim, "(nothing on this page)");
    // help for the selected option + controls
    float hy = H - g_s.fontPx * 4.6f;
    dl->AddLine(ImVec2(pad, hy - 10), ImVec2(W - pad, hy - 10), cDim, 2.f);
    if (!items.empty()) {
        const Option& o = opts[items[(std::min)(g_sel, (int)items.size() - 1)]];
        std::string h = o.help;
        if (!o.key.empty()) h += (h.empty() ? "" : "   ") + std::string("[") + o.key + "]";
        ImGui::SetCursorScreenPos(ImVec2(pad, hy));
        ImGui::PushTextWrapPos(W - pad);
        ImGui::PushStyleColor(ImGuiCol_Text, cDim);
        ImGui::TextWrapped("%s", h.c_str());
        ImGui::PopStyleColor(); ImGui::PopTextWrapPos();
    }
    const char* keys = "A: change   Y: undo   LB/RB: page   B: close";
    dl->AddText(ImVec2(pad, H - g_s.fontPx * 1.4f), cDim, keys);
    DrawBanner(dl, W, H, pad);
    ImGui::End();
    ImGui::Render();
}

bool IsOpen() { return g_open; }
void SetOpen(bool open) { if (open == g_open) return; if (open) { g_open = true; input::SetBlocking(true); } else Close(); }
int PageCount() { return (int)Options::Get().Pages().size(); }
int PageRows(int page) { return (int)PageItems(page).size(); }
void GetCursor(int& page, int& sel) { page = g_page; sel = g_sel; }
void PressForTest(uint32_t buttons) { Navigate(buttons); }
void SetCursor(int page, int sel) {
    int n = PageCount(); if (n <= 0) return;
    g_page = (std::max)(0, (std::min)(page, n - 1));
    g_sel = (std::max)(0, (std::min)(sel, PageRows(g_page) - 1));
}

} } } // namespace vrkit::menu::core
