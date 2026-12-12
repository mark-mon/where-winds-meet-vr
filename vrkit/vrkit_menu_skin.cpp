#include "vrkit_menu_skin.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>

namespace vrkit { namespace menu { namespace skin {
namespace {
// palette of the frame being drawn (set at the top of each Draw*; the menu is drawn from one thread)
struct Pal { ImU32 ink, lift, shade, ivory, text, dim, faint, help, gold, goldDeep, paper, paperInk, seal, jade, jadeDeep, mist, keyBox, keyText, card, sealInk; float cardMix, tileMix; };
Pal P;
bool g_seals = true, g_brush = true;

ImU32 C(unsigned rgb, int a = 255) { return IM_COL32((rgb >> 16) & 0xff, (rgb >> 8) & 0xff, rgb & 0xff, a); }
ImU32 A(ImU32 c, int a) { a = a < 0 ? 0 : a > 255 ? 255 : a; return (c & 0x00ffffffu) | ((ImU32)a << 24); }
int Al(ImU32 c) { return (int)(c >> 24); }
void SetPalette(const Theme& t) {
    P.ink = C(t.panel); P.lift = C(t.panelLift); P.shade = C(t.panelShade); P.ivory = C(t.title); P.text = C(t.text); P.dim = C(t.dim);
    P.faint = C(t.faint); P.help = C(t.help); P.gold = C(t.accent); P.goldDeep = C(t.accentDeep); P.paper = C(t.selected);
    P.paperInk = C(t.selectedText); P.seal = C(t.tag); P.jade = C(t.jade); P.jadeDeep = C(t.jadeDeep); P.mist = C(t.mist);
    P.keyBox = C(t.keyBox); P.keyText = C(t.keyText); P.card = C(t.card); P.sealInk = C(t.sealInk); P.cardMix = t.cardMix; P.tileMix = t.tileMix;
    g_seals = t.marker != Theme::None; g_brush = t.brushStreaks;
}
unsigned Hash(unsigned v) { v ^= v >> 16; v *= 0x7feb352du; v ^= v >> 15; v *= 0x846ca68bu; v ^= v >> 16; return v; }
float Rnd(unsigned k) { return (Hash(k) & 0xffffff) / 16777216.f; }
ImVec2 Size(ImFont* f, float px, const std::string& s) { return f->CalcTextSizeA(px, 1e9f, 0.f, s.c_str()); }
void Text(ImDrawList* dl, ImFont* f, float px, float x, float y, ImU32 c, const std::string& s) { dl->AddText(f, px, ImVec2(floorf(x), floorf(y)), c, s.c_str()); }
// Size that makes s fit into maxW (down to minScale * px); if even that is too wide, s is cut and gets "...".
float Fit(ImFont* f, float px, float maxW, std::string& s, float minScale = 0.8f) {
    float w = Size(f, px, s).x;
    if (w <= maxW || maxW <= 0) return px;
    float p2 = (std::max)(px * minScale, floorf(px * maxW / w * 100.f) / 100.f);
    if (Size(f, p2, s).x <= maxW) return p2;
    while (s.size() > 1 && Size(f, p2, s + "...").x > maxW) s.pop_back();
    while (!s.empty() && s.back() == ' ') s.pop_back();
    s += "...";
    return p2;
}
// shapes that must not get anti-aliased seams between neighbouring pieces
struct NoAA { ImDrawList* dl; ImDrawListFlags f; NoAA(ImDrawList* d) : dl(d), f(d->Flags) { dl->Flags &= ~ImDrawListFlags_AntiAliasedFill; } ~NoAA() { dl->Flags = f; } };

// A horizontal brush stroke: swells quickly from a point, thins out into a dry tail, with a gentle wave.
void Brush(ImDrawList* dl, float x0, float x1, float yc, float th, ImU32 c, unsigned seed, float peak = 0.18f) {
    if (x1 <= x0) return;
    NoAA na(dl);
    const int n = (std::max)(10, (int)((x1 - x0) / 4.f)), a0 = Al(c);
    float px0 = x0, pt = 0.f, pw = 0.f;
    const float ph = Rnd(seed) * 6.28f;
    for (int i = 1; i <= n; ++i) {
        const float s = i / (float)n, x = x0 + (x1 - x0) * s;
        const float prof = s < peak ? sqrtf(s / peak) : powf((1.f - s) / (1.f - peak), 0.75f);
        const float t = th * prof * (0.9f + 0.2f * Rnd(seed * 31 + i));
        const float w = th * 0.18f * sinf(s * 5.f + ph);
        const int a = (int)(a0 * (0.45f + 0.55f * prof));
        dl->AddQuadFilled(ImVec2(px0, yc + pw - pt * 0.5f), ImVec2(x, yc + w - t * 0.5f), ImVec2(x, yc + w + t * 0.5f), ImVec2(px0, yc + pw + pt * 0.5f), A(c, a));
        px0 = x; pt = t; pw = w;
    }
}
// A hairline that fades out at both ends.
void Hair(ImDrawList* dl, float x0, float x1, float y, float th, ImU32 c) {
    const float xm = (x0 + x1) * 0.5f; const ImU32 z = A(c, 0);
    dl->AddRectFilledMultiColor(ImVec2(x0, y), ImVec2(xm, y + th), z, c, c, z);
    dl->AddRectFilledMultiColor(ImVec2(xm, y), ImVec2(x1, y + th), c, z, z, c);
}
void VHair(ImDrawList* dl, float x, float y0, float y1, float th, ImU32 c) {
    const float ym = (y0 + y1) * 0.5f; const ImU32 z = A(c, 0);
    dl->AddRectFilledMultiColor(ImVec2(x, y0), ImVec2(x + th, ym), z, z, c, c);
    dl->AddRectFilledMultiColor(ImVec2(x, ym), ImVec2(x + th, y1), c, c, z, z);
}
// Cinnabar seal: a square stamp with a carved inner border, worn a little, optionally with letters.
void Seal(ImDrawList* dl, ImFont* f, float x, float y, float s, const char* glyph, unsigned seed, int alpha = 255) {
    if (!g_seals) return;
    const ImU32 red = A(P.seal, alpha * Al(P.seal) / 255), paper = A(P.sealInk, alpha * 235 / 255);
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + s, y + s), red, s * 0.07f);
    // uneven ink at the edges: a few slightly bigger or smaller bites
    for (int k = 0; k < 4; ++k) {
        const float o = s * (0.15f + 0.7f * Rnd(seed + k)), d = s * 0.035f;
        if (k == 0) dl->AddRectFilled(ImVec2(x + o, y - d), ImVec2(x + o + s * 0.18f, y), red);
        if (k == 1) dl->AddRectFilled(ImVec2(x + s, y + o), ImVec2(x + s + d, y + o + s * 0.2f), red);
        if (k == 2) dl->AddRectFilled(ImVec2(x + o, y + s), ImVec2(x + o + s * 0.15f, y + s + d), red);
    }
    if (s >= 30.f) {
        const float in = s * 0.11f;
        dl->AddRect(ImVec2(x + in, y + in), ImVec2(x + s - in, y + s - in), A(paper, alpha * 200 / 255), s * 0.03f, 0, (std::max)(1.5f, s * 0.04f));
    } else {
        const float in = s * 0.2f;
        dl->AddRect(ImVec2(x + in, y + in), ImVec2(x + s - in, y + s - in), A(paper, alpha * 170 / 255), 0.f, 0, 1.4f);
    }
    if (glyph && *glyph && f) {
        const float gpx = s * 0.46f; const ImVec2 ts = Size(f, gpx, glyph);
        Text(dl, f, gpx, x + (s - ts.x) * 0.5f, y + (s - ts.y) * 0.5f - gpx * 0.04f, paper, glyph);
    }
    // worn specks where the paste did not take
    for (int k = 0; k < (s >= 30.f ? 14 : 4); ++k) {
        const float sx = x + s * (0.08f + 0.84f * Rnd(seed * 7 + k)), sy = y + s * (0.08f + 0.84f * Rnd(seed * 13 + k));
        dl->AddCircleFilled(ImVec2(sx, sy), s * (0.008f + 0.02f * Rnd(seed * 17 + k)), A(P.sealInk, alpha * (40 + (int)(60 * Rnd(seed * 19 + k))) / 255), 6);
    }
}
// Key-fret corner (hui wen): an L along the frame with a small square spiral inside. sx, sy = +-1 towards the panel.
void Fret(ImDrawList* dl, float x, float y, float sx, float sy, float L, ImU32 c, float th) {
    const float u = L / 8.f;
    ImVec2 a[3] = { {x, y + sy * L}, {x, y}, {x + sx * L, y} };
    dl->AddPolyline(a, 3, c, 0, th);
    ImVec2 b[6] = { {x + sx * u * 2, y + sy * u * 5.5f}, {x + sx * u * 2, y + sy * u * 2}, {x + sx * u * 5.5f, y + sy * u * 2},
                    {x + sx * u * 5.5f, y + sy * u * 4}, {x + sx * u * 4, y + sy * u * 4}, {x + sx * u * 4, y + sy * u * 3.2f} };
    dl->AddPolyline(b, 6, c, 0, th);
}
// Ink-wash peaks: pointed karst hills whose feet dissolve into mist (alpha fades downwards).
void Mountains(ImDrawList* dl, float x0, float x1, float yBase, float hMax, ImU32 c, unsigned seed, int peaks) {
    NoAA na(dl);
    float cx[8], hh[8], ww[8];
    peaks = (std::min)(peaks, 8);
    for (int k = 0; k < peaks; ++k) {
        cx[k] = x0 + (x1 - x0) * ((k + 0.2f + 0.6f * Rnd(seed + k * 3)) / peaks);
        hh[k] = hMax * (0.45f + 0.55f * Rnd(seed + k * 3 + 1));
        ww[k] = (x1 - x0) / peaks * (0.35f + 0.35f * Rnd(seed + k * 3 + 2));
    }
    const int a = Al(c);
    for (float x = x0; x < x1; x += 1.f) {
        float h = 0.f;
        for (int k = 0; k < peaks; ++k) { const float d = (x - cx[k]) / ww[k]; h = (std::max)(h, hh[k] * expf(-powf(fabsf(d) * (d < 0 ? 1.15f : 0.9f), 1.05f))); }
        h += hMax * 0.035f * sinf(x * 0.21f + seed) * sinf(x * 0.05f);
        if (h < 2.f) continue;
        // fade towards the ends of the range too
        const float e = (std::min)(1.f, (std::min)(x - x0, x1 - x) / ((x1 - x0) * 0.15f));
        const ImU32 top = A(c, (int)(a * e)), bot = A(c, 0);
        dl->AddRectFilledMultiColor(ImVec2(x, yBase - h), ImVec2(x + 1.f, yBase), top, top, bot, bot);
    }
}
// Controller button glyph centred vertically on cy: a ring for A/B/X/Y, a pill for LB/RB, a cross for the D-pad ("+").
float Button(ImDrawList* dl, ImFont* f, float px, float x, float cy, const char* k) {
    const float h = px * 1.22f;
    if (!strcmp(k, "+")) {
        const float r = h * 0.5f, t = h * 0.17f;
        dl->AddRectFilled(ImVec2(x + r - t, cy - r), ImVec2(x + r + t, cy + r), A(P.ivory, 200), t * 0.4f);
        dl->AddRectFilled(ImVec2(x, cy - t), ImVec2(x + 2 * r, cy + t), A(P.ivory, 200), t * 0.4f);
        return h;
    }
    const ImVec2 ts = Size(f, px, k);
    if (strlen(k) == 1) {
        const float r = h * 0.5f;
        dl->AddCircleFilled(ImVec2(x + r, cy), r, P.keyBox, 28);
        dl->AddCircle(ImVec2(x + r, cy), r - 0.75f, A(P.gold, 170), 28, 1.5f);
        Text(dl, f, px, x + r - ts.x * 0.5f, cy - ts.y * 0.5f - px * 0.02f, P.keyText, k);
        return h;
    }
    const float w = ts.x + h * 0.7f;
    dl->AddRectFilled(ImVec2(x, cy - h * 0.5f), ImVec2(x + w, cy + h * 0.5f), P.keyBox, h * 0.5f);
    dl->AddRect(ImVec2(x, cy - h * 0.5f), ImVec2(x + w, cy + h * 0.5f), A(P.gold, 170), h * 0.5f, 0, 1.5f);
    Text(dl, f, px, x + (w - ts.x) * 0.5f, cy - ts.y * 0.5f - px * 0.02f, P.keyText, k);
    return w;
}
// Arrow heads either side of a value that can be stepped.
void Arrow(ImDrawList* dl, float x, float cy, float s, bool right, ImU32 c) {
    if (right) dl->AddTriangleFilled(ImVec2(x + s, cy), ImVec2(x, cy - s), ImVec2(x, cy + s), c);
    else dl->AddTriangleFilled(ImVec2(x, cy), ImVec2(x + s, cy + s), ImVec2(x + s, cy - s), c);
}
void Diamond(ImDrawList* dl, float cx, float cy, float r, ImU32 c) {
    ImVec2 p[4] = { {cx, cy - r}, {cx + r, cy}, {cx, cy + r}, {cx - r, cy} };
    dl->AddConvexPolyFilled(p, 4, c);
}
// Help texts were written with hard line breaks for an older, wider layout. Join those lines into one paragraph, but
// keep a break before a line that starts a list item ("Head: ...", "Game window: ...").
std::string Reflow(const std::string& s) {
    std::string out; size_t i = 0;
    while (i <= s.size()) {
        const size_t e = s.find('\n', i);
        std::string line = s.substr(i, e == std::string::npos ? std::string::npos : e - i);
        if (!out.empty()) {
            const size_t p = line.find(':');
            bool item = p != std::string::npos && p > 0 && p <= 22 && line.find('.') > p && !(line[0] >= 'a' && line[0] <= 'z');
            if (item) { int words = 1; for (size_t k = 0; k < p; ++k) if (line[k] == ' ') ++words; item = words <= 3; }
            out += item ? "\n" : " ";
        }
        out += line;
        if (e == std::string::npos) break;
        i = e + 1;
    }
    return out;
}
// The panel itself: ink, lighter at the top, darker at the edges, a double gold frame with fret corners.
void Panel(ImDrawList* dl, float x0, float y0, float x1, float y1, float px, int a, float round) {
    const float w = x1 - x0, h = y1 - y0;
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), A(P.ink, a), round);
    dl->AddRectFilledMultiColor(ImVec2(x0, y0 + round * 0.3f), ImVec2(x1, y0 + h * 0.36f), A(P.lift, a * 120 / 255), A(P.lift, a * 70 / 255), A(P.lift, 0), A(P.lift, 0));
    dl->AddRectFilledMultiColor(ImVec2(x0, y0 + h * 0.62f), ImVec2(x1, y1 - round * 0.3f), A(P.shade, 0), A(P.shade, 0), A(P.shade, 120), A(P.shade, 120));
    dl->AddRectFilledMultiColor(ImVec2(x0, y0 + round * 0.3f), ImVec2(x0 + w * 0.1f, y1 - round * 0.3f), A(P.shade, 90), A(P.shade, 0), A(P.shade, 0), A(P.shade, 90));
    dl->AddRectFilledMultiColor(ImVec2(x1 - w * 0.1f, y0 + round * 0.3f), ImVec2(x1, y1 - round * 0.3f), A(P.shade, 0), A(P.shade, 90), A(P.shade, 90), A(P.shade, 0));
    const float i1 = px * 0.36f, i2 = px * 0.56f;
    dl->AddRect(ImVec2(x0 + i1, y0 + i1), ImVec2(x1 - i1, y1 - i1), A(P.gold, 120), round * 0.6f, 0, 1.6f);
    dl->AddRect(ImVec2(x0 + i2, y0 + i2), ImVec2(x1 - i2, y1 - i2), A(P.goldDeep, 70), round * 0.4f, 0, 1.f);
    if (g_brush) {
        const float L = px * 0.95f, o = i1 + px * 0.2f; const ImU32 fc = A(P.gold, 175);
        Fret(dl, x0 + o, y0 + o, 1, 1, L, fc, 1.6f);  Fret(dl, x1 - o, y0 + o, -1, 1, L, fc, 1.6f);
        Fret(dl, x0 + o, y1 - o, 1, -1, L, fc, 1.6f); Fret(dl, x1 - o, y1 - o, -1, -1, L, fc, 1.6f);
    }
}
float Lum(ImU32 c) { return (0.2126f * (c & 0xff) + 0.7152f * ((c >> 8) & 0xff) + 0.0722f * ((c >> 16) & 0xff)) / 255.f; }
// Ensō: one brushed ink circle, thick where the brush lands, a dry thin tail, a small gap where it lifts.
void Enso(ImDrawList* dl, float cx, float cy, float r, float th, ImU32 c, unsigned seed) {
    NoAA na(dl);
    const float a0 = -1.9f + 0.4f * Rnd(seed), span = 5.75f; const int n = 160, al = Al(c);
    ImVec2 po, pi; bool have = false;
    for (int i = 0; i <= n; ++i) {
        const float s = i / (float)n, a = a0 + span * s;
        const float prof = s < 0.06f ? sqrtf(s / 0.06f) : powf(1.f - (s - 0.06f) / 0.94f, 0.55f);
        const float w = th * (0.25f + 0.75f * prof) * (0.88f + 0.24f * Rnd(seed * 7 + i / 6));
        const float rr = r * (1.f + 0.025f * sinf(a * 3.f + seed));
        const ImVec2 o(cx + cosf(a) * (rr + w * 0.5f), cy + sinf(a) * (rr + w * 0.5f)), in(cx + cosf(a) * (rr - w * 0.5f), cy + sinf(a) * (rr - w * 0.5f));
        if (have) dl->AddQuadFilled(po, o, in, pi, A(c, (int)(al * (0.35f + 0.65f * prof))));
        po = o; pi = in; have = true;
    }
}
// ---- 2026-12-06 layout (JJ: "more consistent with our Assassin's Creed mods", "a bit small", "bland"): a square panel,
// the AC panels' structure in Where Winds Meet's ink-and-paper look - eyebrow + title + status chips, numbered page
// boxes, "SECTION nn" + page heading + a line about the page, every row with its explanation under it (all of it under
// the selected row, which becomes a cinnabar card), sub-headings inside a page, a button grid for big choices.
// Spaced capitals: each glyph drawn on its own with `tr` extra advance (UTF-8 sequences kept together).
std::string Upper(std::string s) { for (char& c : s) if (c >= 'a' && c <= 'z') c = char(c - 32); return s; }
std::vector<std::string> Glyphs(const std::string& s) {
    std::vector<std::string> g;
    for (size_t i = 0; i < s.size(); ++i) { if ((s[i] & 0xC0) == 0x80 && !g.empty()) g.back() += s[i]; else g.push_back(std::string(1, s[i])); }
    return g;
}
float TrackedW(ImFont* f, float px, const std::string& s, float tr) {
    float w = 0; for (auto& g : Glyphs(s)) w += Size(f, px, g).x + tr;
    return w > 0 ? w - tr : 0;
}
float Tracked(ImDrawList* dl, ImFont* f, float px, float x, float y, ImU32 c, const std::string& s, float tr) {
    for (auto& g : Glyphs(s)) { Text(dl, f, px, x, y, c, g); x += Size(f, px, g).x + tr; }
    return x;
}
// Key-fret band (hui wen): a running square spiral between two rules, height h centred on y.
void FretBand(ImDrawList* dl, float x0, float x1, float y, float h, ImU32 c, float th = 1.2f) {
    const float u = h / 4.f, step = u * 5.f, top = y - h * 0.5f;
    dl->AddLine(ImVec2(x0, top - u * 0.8f), ImVec2(x1, top - u * 0.8f), c, 1.f);
    dl->AddLine(ImVec2(x0, top + h + u * 0.8f), ImVec2(x1, top + h + u * 0.8f), c, 1.f);
    for (float x = x0; x + step <= x1 + 0.5f; x += step) {
        const ImVec2 p[8] = { {x, top + h}, {x, top}, {x + 4 * u, top}, {x + 4 * u, top + 3 * u}, {x + u, top + 3 * u},
                              {x + u, top + u}, {x + 3 * u, top + u}, {x + 3 * u, top + 2 * u} };
        dl->AddPolyline(p, 8, c, 0, th);
        dl->AddLine(ImVec2(x, top + h), ImVec2(x + step, top + h), c, th);
    }
}
// Corner brackets of a framed area (the AC panels' content frame).
void Brackets(ImDrawList* dl, float x0, float y0, float x1, float y1, float L, ImU32 c, float th) {
    const ImVec2 a[3] = { {x0, y0 + L}, {x0, y0}, {x0 + L, y0} }, b[3] = { {x1 - L, y0}, {x1, y0}, {x1, y0 + L} },
                 d[3] = { {x0, y1 - L}, {x0, y1}, {x0 + L, y1} }, e[3] = { {x1 - L, y1}, {x1, y1}, {x1, y1 - L} };
    dl->AddPolyline(a, 3, c, 0, th); dl->AddPolyline(b, 3, c, 0, th); dl->AddPolyline(d, 3, c, 0, th); dl->AddPolyline(e, 3, c, 0, th);
}
ImU32 Mix(ImU32 a, ImU32 b, float t, int alpha) {
    auto ch = [&](int s) { return (int)(((a >> s) & 0xff) * (1 - t) + ((b >> s) & 0xff) * t); };
    return IM_COL32(ch(0), ch(8), ch(16), alpha);
}
// First sentence of a help text (for the line under a row that is not selected).
std::string FirstSentence(const std::string& h) {
    std::string s = Reflow(h);
    for (char& c : s) if (c == '\n') c = ' ';
    for (size_t i = 0; i + 1 < s.size(); ++i)
        if ((s[i] == '.' || s[i] == ':') && s[i + 1] == ' ' && i > 12) return s.substr(0, s[i] == '.' ? i + 1 : i);
    return s;
}
float HeaderBottom(float px, const Theme& t) { const float M = px * 1.4f; return M * 0.9f + px * 0.85f + px * t.titleScale * 1.12f * 1.18f + px * 0.35f; }
} // namespace

void Draw(ImDrawList* dl, const Model& m, const Fonts& fn) {
    const Theme& t = m.theme;
    SetPalette(t);
    ImFont* fb = fn.body ? fn.body : ImGui::GetFont(); ImFont* fi = (fn.italic && t.italicNumbers) ? fn.italic : fb; ImFont* ft = fn.title ? fn.title : fb;
    ImFont* fit = fn.italic ? fn.italic : fb;
    const float W = m.W, H = m.H, px = m.fontPx, M = px * 1.4f, small = px * 0.72f, caps = px * 0.56f, track = px * 0.1f;
    const int a = (int)(m.alpha * 255.f);
    Panel(dl, 0, 0, W, H, px, a, px * 0.45f);
    // a soft moonlit glow up and right, a warm one low left, drifting gold motes
    for (int k = 0; k < 40; ++k) dl->AddCircleFilled(ImVec2(W * 0.68f, H * 0.30f), W * 0.62f * (1.f - k / 44.f), A(P.lift, 2), 96);
    for (int k = 0; k < 26; ++k) dl->AddCircleFilled(ImVec2(W * 0.16f, H * 0.86f), W * 0.36f * (1.f - k / 30.f), A(P.card, 1), 72);
    for (int k = 0; k < 46; ++k) {
        const float x = W * (0.04f + 0.92f * Rnd(900 + k)), y = H * (0.05f + 0.9f * Rnd(1900 + k)), r = 0.8f + 1.6f * Rnd(2900 + k);
        dl->AddCircleFilled(ImVec2(x, y), r, A(P.gold, 30 + (int)(70 * Rnd(3900 + k))), 8);
    }
    if (g_brush) {   // key-fret bands along the top and the foot, inside the frame
        FretBand(dl, px * 1.3f, W - px * 1.3f, px * 0.92f, px * 0.3f, A(P.gold, 70));
        FretBand(dl, px * 1.3f, W - px * 1.3f, H - px * 0.92f, px * 0.3f, A(P.gold, 70));
    }

    // ---- header: seal, eyebrow in spaced capitals, title (a trailing "VR" smaller in gold), status chips
    const float tpx = px * t.titleScale * 1.12f, eyY = M * 0.9f, tY = eyY + px * 0.85f;
    std::string name = m.title, tag;
    if (name.size() > 3 && name.compare(name.size() - 3, 3, " VR") == 0) { tag = "VR"; name.resize(name.size() - 3); }
    float tx = M;
    if (g_seals) { const float s = tY + tpx * 1.05f - eyY; Seal(dl, ft, M, eyY + px * 0.05f, s, "VR", 11u); tx = M + s + px * 0.6f; }
    {
        const std::string eb = m.eyebrow.empty() ? Upper(name) + "  \xC2\xB7  VR SETTINGS" : Upper(m.eyebrow);
        Tracked(dl, fb, caps, tx, eyY, A(P.gold, 230), eb, track * 1.2f);
        Text(dl, ft, tpx, tx, tY, P.ivory, name);
        if (!tag.empty()) {
            const float x2 = tx + Size(ft, tpx, name).x + px * 0.35f, tg = tpx * 0.62f;
            Text(dl, ft, tg, x2, tY + tpx * 0.86f - tg * 0.86f, P.gold, tag);
        }
    }
    if (!m.status.empty()) {   // chips, right-aligned, on the title's middle
        std::vector<std::string> chips; { size_t s0 = 0; while (true) { size_t e = m.status.find('|', s0);
            std::string c = m.status.substr(s0, e == std::string::npos ? e : e - s0);
            while (!c.empty() && c.front() == ' ') c.erase(0, 1); while (!c.empty() && c.back() == ' ') c.pop_back();
            if (!c.empty()) chips.push_back(Upper(c)); if (e == std::string::npos) break; s0 = e + 1; } }
        const float cpx = px * 0.54f, ch = px * 1.12f, cy = tY + tpx * 0.55f, gap = px * 0.3f, padx = px * 0.45f, dot = px * 0.09f;
        float x = W - M;
        for (int i = (int)chips.size() - 1; i >= 0; --i) {
            const float w = TrackedW(fb, cpx, chips[i], track) + padx * 2 + dot * 2 + px * 0.3f;
            if (x - w < tx + Size(ft, tpx, name).x + px * 2.4f) break;   // no room left beside the title
            const float x0 = x - w;
            dl->AddRectFilled(ImVec2(x0, cy - ch * 0.5f), ImVec2(x, cy + ch * 0.5f), A(P.ink, 200), 3.f);
            dl->AddRect(ImVec2(x0, cy - ch * 0.5f), ImVec2(x, cy + ch * 0.5f), A(P.gold, 160), 3.f, 0, 1.4f);
            dl->AddCircleFilled(ImVec2(x0 + padx + dot, cy), dot, i == 0 ? P.seal : P.gold, 10);
            Tracked(dl, fb, cpx, x0 + padx + dot * 2 + px * 0.3f, cy - cpx * 0.62f, P.ivory, chips[i], track);
            x = x0 - gap;
        }
    }
    const float divY = tY + tpx * 1.18f + px * 0.35f;
    Hair(dl, M - px * 0.3f, W - M + px * 0.3f, divY, 1.2f, A(P.gold, 90));
    if (g_brush) {
        Brush(dl, M - px * 0.25f, M + W * 0.3f, divY + 0.5f, px * 0.16f, A(P.ivory, 175), 3u, 0.12f);
        Brush(dl, W - M - W * 0.14f, W - M + px * 0.2f, divY + 0.5f, px * 0.09f, A(P.gold, 160), 5u, 0.7f);
    }

    // ---- body
    const float footH = px * 2.8f, top = divY + px * 0.75f, bottom = H - footH;
    const float sx0 = M, sx1 = M + px * 8.4f, cx0 = sx1 + px * 0.9f, cx1 = W - M;

    // ---- left column: numbered page boxes; moon and ink-wash mountains under them
    if (g_brush) {
        const float yb = bottom - px * 0.3f, mx = sx0 + (sx1 - sx0) * 0.7f, my = yb - px * 6.4f;
        dl->AddCircle(ImVec2(mx, my), px * 1.6f, A(P.gold, 26), 64, 1.f);
        dl->AddCircleFilled(ImVec2(mx, my), px * 1.05f, A(P.paper, 8), 48);
        dl->AddCircleFilled(ImVec2(mx, my), px * 0.52f, A(P.paper, 150), 48);
        dl->AddCircleFilled(ImVec2(mx + px * 0.18f, my - px * 0.09f), px * 0.43f, A(P.ink, 235), 48);   // a crescent
        Mountains(dl, sx0 - px * 0.3f, sx1 + px * 0.3f, yb - px * 1.7f, px * 4.6f, A(P.mist, 38), 7u, 3);
        Mountains(dl, sx0 - px * 0.3f, sx1 + px * 0.3f, yb, px * 3.0f, A(P.mist, 80), 23u, 4);
    }
    {
        const int np = (int)m.pages.size();
        const float avail = (bottom - px * 4.2f) - top, gap = px * 0.3f;
        const float itemH = np > 0 ? (std::min)(px * 1.6f, avail / np - gap) : px;
        const float ppx = (std::min)(px * 0.86f, itemH * 0.56f);
        for (int p = 0; p < np; ++p) {
            const bool cur = p == m.page;
            const float iy = top + p * (itemH + gap), cy = iy + itemH * 0.5f;
            if (cur) {
                dl->AddRectFilledMultiColor(ImVec2(sx0, iy), ImVec2(sx1, iy + itemH), Mix(P.ink, P.card, P.tileMix, 255), Mix(P.ink, P.card, P.tileMix * 0.9f, 255), Mix(P.ink, P.card, P.tileMix * 0.9f, 255), Mix(P.ink, P.card, P.tileMix, 255));
                dl->AddRect(ImVec2(sx0, iy), ImVec2(sx1, iy + itemH), P.gold, 2.f, 0, 1.8f);
            } else {
                dl->AddRectFilled(ImVec2(sx0, iy), ImVec2(sx1, iy + itemH), A(P.ink, a * 150 / 255), 2.f);
                dl->AddRect(ImVec2(sx0, iy), ImVec2(sx1, iy + itemH), A(P.gold, 55), 2.f, 0, 1.2f);
            }
            char num[8]; snprintf(num, sizeof num, "%02d", p + 1);
            const float npx = ppx * 0.8f, nx = sx0 + px * 0.42f;
            const bool lightBox = cur && Lum(Mix(P.ink, P.card, P.tileMix, 255)) > 0.55f;
            Text(dl, fi, npx, nx, cy - npx * 0.6f, lightBox ? A(P.paperInk, 170) : cur ? P.gold : A(P.gold, 150), num);
            const float lx = nx + Size(fi, npx, "00").x + px * 0.45f;
            std::string nm = m.pages[p];
            const float lpx = Fit(cur ? ft : fb, ppx, sx1 - lx - px * 0.25f, nm, 0.7f);
            const ImVec2 ts = Size(cur ? ft : fb, lpx, nm);
            Text(dl, cur ? ft : fb, lpx, lx, cy - ts.y * 0.5f, lightBox ? P.paperInk : cur ? P.ivory : P.dim, nm);
        }
    }

    // ---- content frame
    const float fy0 = top, fy1 = bottom - px * 0.35f, ip = px * 0.75f, ix0 = cx0 + ip, ix1 = cx1 - ip;
    dl->AddRectFilled(ImVec2(cx0, fy0), ImVec2(cx1, fy1), A(P.shade, 55), 2.f);
    dl->AddRect(ImVec2(cx0, fy0), ImVec2(cx1, fy1), A(P.gold, 45), 2.f, 0, 1.f);
    Brackets(dl, cx0, fy0, cx1, fy1, px * 0.55f, A(P.gold, 210), 1.8f);
    if (g_brush) Enso(dl, cx1 - px * 4.6f, fy1 - px * 4.4f, px * 3.4f, px * 0.95f, A(P.ivory, 13), 41u);   // faint ensō behind the rows

    // ---- page heading: SECTION nn, the page name, a line about it
    float y = fy0 + ip * 0.8f;
    {
        char sec[32]; snprintf(sec, sizeof sec, "SECTION %02d", m.page + 1);
        Tracked(dl, fb, caps, ix0, y, A(P.gold, 220), sec, track * 1.3f);
        if (m.pages.size() > 1) {
            char pg[32]; snprintf(pg, sizeof pg, "%d of %d", m.page + 1, (int)m.pages.size());
            const ImVec2 ps = Size(fit, small, pg);
            Text(dl, fit, small, ix1 - ps.x, y - small * 0.1f, P.dim, pg);
        }
        y += caps * 1.45f;
        const std::string pageName = m.pages.empty() ? std::string() : m.pages[(std::min)(m.page, (int)m.pages.size() - 1)];
        std::string hn = pageName; const float hpx = Fit(ft, px * 1.4f, (ix1 - ix0) * 0.9f, hn, 0.75f);
        Text(dl, ft, hpx, ix0, y, P.ivory, hn);
        const float hw = Size(ft, hpx, hn).x;
        y += hpx * 1.12f;
        if (g_brush) Brush(dl, ix0 - px * 0.1f, ix0 + hw + px * 1.2f, y, px * 0.11f, A(P.gold, 200), 9u, 0.1f);
        y += px * 0.3f;
        if (!m.pageNote.empty()) {
            std::string pn = m.pageNote; const float npx = Fit(fb, px * 0.74f, ix1 - ix0, pn, 0.8f);
            Text(dl, fb, npx, ix0, y, P.help, pn);
            y += npx * 1.5f;
        } else y += px * 0.25f;
    }

    // ---- rows: heights first (the selected row is taller: its whole explanation, the button grid)
    const int n = (int)m.rows.size();
    const float lab = px, pv = px * 0.36f, spx = px * 0.66f, hpx = px * 0.7f, ghH = px * 1.45f;
    const float segH = px * 1.95f, segGap = px * 0.24f;
    const float valW = px * 6.6f;   // room kept free on the label line for the value
    const float helpWrap = ix1 - ix0 - px * 0.5f, sumW = ix1 - ix0 - px * 0.6f;
    auto segRows = [&](const Row& o) { return o.segmented ? ((int)o.choiceLabels.size() + 1) / 2 : 0; };
    std::vector<float> rh(n);
    for (int r = 0; r < n; ++r) {
        const Row& o = m.rows[r]; const bool sel = r == m.sel;
        float h = pv * 2 + lab * 1.2f;
        (void)sel; if (!o.help.empty()) h += spx * 1.32f;   // STEADYROWS: same height selected or not
        if (o.segmented) h += px * 0.3f + segRows(o) * (segH + segGap);
        rh[r] = h;
    }
    auto header = [&](int r, int first) { return !m.rows[r].group.empty() && (r == first || m.rows[r].group != m.rows[r - 1].group); };
    auto span = [&](int a0, int b0) { float s = 0; for (int r = a0; r <= b0; ++r) s += rh[r] + (header(r, a0) ? ghH : 0.f); return s; };
    const float helpBoxH = hpx * 1.22f * 3.f + px * 0.55f;   // STEADYROWS: fixed box for the selected row's whole explanation
    const float listTop = y, listBottom = fy1 - ip * 0.5f - helpBoxH, avail = listBottom - listTop;
    // STEADYSCROLL (JJ 2026-12-06: going down from the 3D-mode buttons "the whole list jumps up ... very jolting"): the list
    // keeps its scroll position from frame to frame and moves only as far as needed to show the whole selected row (it
    // used to re-centre on the selection every frame). A new page starts at the top.
    static int s_first = 0, s_page = -1, s_n = -1;
    if (m.page != s_page || n != s_n) { s_page = m.page; s_n = n; s_first = 0; }
    int first = 0, last = n - 1;
    if (n > 0 && span(0, n - 1) > avail) {
        const int s = (std::min)((std::max)(m.sel, 0), n - 1);
        first = (std::min)((std::max)(s_first, 0), n - 1);
        if (s < first) first = s;                                        // selection above the view: it becomes the top row
        while (first < s && span(first, s) > avail) ++first;             // selection below: scroll just enough to show all of it
        while (first > 0 && span(first - 1, n - 1) <= avail) --first;    // no empty space left under the last row
        last = first; while (last + 1 < n && span(first, last + 1) <= avail) ++last;
        if (last < s) last = s;
    }
    s_first = first;
    const float arrow = px * 0.19f, arrowGap = px * 0.28f, vr = ix1 - px * 0.05f, vEnd = vr - arrow - arrowGap;
    float ry = listTop;
    for (int r = first; r <= last && r < n; ++r) {
        const Row& o = m.rows[r];
        const bool sel = r == m.sel;
        if (header(r, first)) {   // sub-heading: spaced gold capitals and a rule to the right
            const float gy = ry + ghH * 0.42f;
            const float x2 = Tracked(dl, fb, caps, ix0, gy - caps * 0.55f, A(P.gold, 235), Upper(o.group), track * 1.4f);
            Hair(dl, x2 + px * 0.4f, ix1 + px * 0.2f, gy, 1.f, A(P.gold, 80));
            ry += ghH;
        } else if (r > first && !sel && r - 1 != m.sel) Hair(dl, ix0, ix1, ry, 1.f, A(P.ivory, 24));
        const float y0 = ry, y1 = ry + rh[r], cy = y0 + pv + lab * 0.6f, ty = cy - lab * 0.6f;
        ry = y1;
        if (sel) {   // the cinnabar card with a gold edge and a small seal on its left edge
            const float x0 = ix0 - px * 0.4f, x1 = ix1 + px * 0.2f;
            dl->AddRectFilled(ImVec2(x0 + 3, y0 + 5), ImVec2(x1 + 3, y1 + 2), A(P.shade, 150), 3.f);
            dl->AddRectFilledMultiColor(ImVec2(x0, y0 + 2), ImVec2(x1, y1 - 2), Mix(P.ink, P.card, P.cardMix, 250), Mix(P.ink, P.card, P.cardMix * 0.55f, 250), Mix(P.ink, P.card, P.cardMix * 0.4f, 250), Mix(P.ink, P.card, P.cardMix * 0.8f, 250));
            dl->AddRect(ImVec2(x0, y0 + 2), ImVec2(x1, y1 - 2), P.gold, 2.f, 0, 1.8f);
            if (g_seals) Seal(dl, nullptr, x0 - px * 0.24f, cy - px * 0.24f, px * 0.48f, nullptr, 200u + r);
        }
        const ImU32 cLabel = sel ? P.ivory : P.text, cValue = sel ? P.gold : P.ivory, cAcc = P.gold, cDim = P.dim;

        // ---- value (from the right) on the label line
        float left = vEnd;
        const bool info = o.type == RowChoice && o.choiceCount <= 1;
        const bool stepper = !info && o.type != RowAction && !o.segmented;
        if (o.type == RowAction) {
            const char* rt = "RUN"; const float bpx = px * 0.58f, tw = TrackedW(fb, bpx, rt, track);
            const float g = px * 0.9f, bw = tw + g + px * 1.2f, bh = px * 1.05f, bx1 = vEnd + arrow + arrowGap, bx0 = bx1 - bw;
            dl->AddRectFilled(ImVec2(bx0, cy - bh * 0.5f), ImVec2(bx1, cy + bh * 0.5f), sel ? Mix(P.ink, P.card, P.tileMix, 255) : A(P.ink, 200), 2.f);
            dl->AddRect(ImVec2(bx0, cy - bh * 0.5f), ImVec2(bx1, cy + bh * 0.5f), sel ? P.gold : A(P.gold, 120), 2.f, 0, 1.4f);
            Button(dl, fb, small * 0.8f, bx0 + px * 0.35f, cy, "A");
            Tracked(dl, fb, bpx, bx0 + px * 0.45f + g, cy - bpx * 0.62f, sel ? (Lum(Mix(P.ink, P.card, P.tileMix, 255)) > 0.55f ? P.paperInk : P.ivory) : P.dim, rt, track);
            left = bx0;
        } else if (o.type == RowBool) {
            const float tw = px * 1.6f, th = px * 0.78f, tx1 = vEnd + arrow + arrowGap, tx0 = tx1 - tw, r0 = th * 0.5f;
            if (o.on) {
                dl->AddRectFilled(ImVec2(tx0, cy - r0), ImVec2(tx1, cy + r0), Mix(P.ink, P.gold, 0.3f, 255), r0);
                dl->AddRect(ImVec2(tx0, cy - r0), ImVec2(tx1, cy + r0), P.gold, r0, 0, 1.8f);
                dl->AddCircleFilled(ImVec2(tx1 - r0, cy), r0 - 4.f, P.gold, 24);
                dl->AddCircleFilled(ImVec2(tx1 - r0, cy), r0 * 0.32f, Mix(P.ink, P.gold, 0.15f, 255), 16);
            } else {
                dl->AddRectFilled(ImVec2(tx0, cy - r0), ImVec2(tx1, cy + r0), A(P.ink, 200), r0);
                dl->AddRect(ImVec2(tx0, cy - r0), ImVec2(tx1, cy + r0), A(P.dim, 150), r0, 0, 1.6f);
                dl->AddCircleFilled(ImVec2(tx0 + r0, cy), r0 - 5.f, A(P.dim, 200), 24);
            }
            const char* st = o.on ? "ON" : "OFF"; const float bpx = px * 0.6f, sw = TrackedW(fb, bpx, st, track);
            Tracked(dl, fb, bpx, tx0 - px * 0.35f - sw, cy - bpx * 0.62f, o.on ? P.gold : cDim, st, track);
            left = tx0 - px * 0.35f - sw;
        } else if (o.type == RowNumber) {
            const float vpx = px * 0.92f; const ImVec2 vs = Size(fi, vpx, o.value);
            const float colW = (std::max)(px * 2.3f, vs.x);
            Text(dl, fi, vpx, vEnd - vs.x, cy - vpx * 0.6f, cValue, o.value);
            left = vEnd - colW;
            if (sel) { Arrow(dl, left - arrowGap - arrow, cy, arrow, false, cAcc); left -= arrowGap + arrow; }
            if (o.frac >= 0.f) {
                const float bw = px * 4.0f, bx1 = left - px * 0.5f, bx0 = bx1 - bw, f = (std::min)(1.f, (std::max)(0.f, o.frac));
                dl->AddRectFilled(ImVec2(bx0, cy - 1.f), ImVec2(bx1, cy + 1.f), A(P.ivory, 50));
                for (int k = 0; k <= 8; ++k) { const float x = bx0 + bw * k / 8.f; dl->AddLine(ImVec2(x, cy - (k % 4 ? 3.f : 6.f)), ImVec2(x, cy + (k % 4 ? 3.f : 6.f)), A(P.ivory, 55), 1.f); }
                dl->AddRectFilled(ImVec2(bx0, cy - 2.f), ImVec2(bx0 + bw * f, cy + 2.f), P.gold, 2.f);
                const float kx = bx0 + bw * f, ks = px * 0.26f;
                dl->AddTriangleFilled(ImVec2(kx, cy - ks * 1.2f), ImVec2(kx + ks, cy + ks * 0.5f), ImVec2(kx - ks, cy + ks * 0.5f), sel ? P.ivory : P.gold);
                left = bx0 - px * 0.2f;
            }
        } else if (!o.segmented) {
            std::string v = o.value; float vpx = px * 0.92f;
            if (info) vpx = Fit(fit, px * 0.86f, (vEnd - ix0) * 0.55f, v, 0.7f);
            const ImVec2 vs2 = Size(info ? fit : fb, vpx, v);
            Text(dl, info ? fit : fb, vpx, vEnd - vs2.x, cy - vpx * 0.6f, info ? cDim : cValue, v);
            left = vEnd - vs2.x;
            if (sel && stepper) { Arrow(dl, left - arrowGap - arrow, cy, arrow, false, cAcc); left -= arrowGap + arrow; }
            if (sel && o.choiceCount >= 2 && o.choiceCount <= 9) {   // which of the choices: a row of dots
                const float dr = px * 0.07f, gap = px * 0.3f;
                const float dx1 = left - px * 0.5f, dx0 = dx1 - gap * (o.choiceCount - 1);
                for (int k = 0; k < o.choiceCount; ++k) {
                    if (k == o.choiceIndex) Diamond(dl, dx0 + gap * k, cy, dr * 2.0f, P.gold);
                    else dl->AddCircleFilled(ImVec2(dx0 + gap * k, cy), dr, A(P.ivory, 110), 12);
                }
                left = dx0 - px * 0.2f;
            }
        }
        if (sel && stepper) Arrow(dl, vr - arrow, cy, arrow, true, cAcc);
        if (o.restart) {
            const char* rs = "RESTART"; const float rpx = px * 0.5f, tw = TrackedW(fb, rpx, rs, track * 0.8f);
            const float bw = tw + px * 0.5f, bh = px * 0.78f, bx1 = left - px * 0.4f, bx0 = bx1 - bw;
            dl->AddRect(ImVec2(bx0, cy - bh * 0.5f), ImVec2(bx1, cy + bh * 0.5f), A(P.seal, 230), 2.f, 0, 1.5f);
            Tracked(dl, fb, rpx, bx0 + px * 0.25f, cy - rpx * 0.62f, A(P.seal, 240), rs, track * 0.8f);
            left = bx0;
        }

        // ---- the label (a leading-space label is a sub-setting: drawn indented with a hook)
        std::string label = o.label; float lx = ix0;
        size_t sp = 0; while (sp < label.size() && label[sp] == ' ') ++sp;
        if (sp > 0) {
            label.erase(0, sp);
            if (!label.empty() && label[0] >= 'a' && label[0] <= 'z') label[0] = char(label[0] - 32);
            const float hx = lx + px * 0.15f;
            ImVec2 hk[3] = { {hx, cy - px * 0.42f}, {hx, cy}, {hx + px * 0.42f, cy} };
            dl->AddPolyline(hk, 3, A(P.gold, 140), 0, 1.6f);
            lx += px * 0.85f;
        }
        const float maxL = (o.segmented ? ix1 : (std::min)(left, ix1 - valW * 0.55f)) - lx - px * 0.4f;
        const float lpx = Fit(sel ? ft : fb, lab, maxL, label, 0.78f);
        Text(dl, sel ? ft : fb, lpx, lx, ty, cLabel, label);

        // ---- explanation under it
        float yy = y0 + pv + lab * 1.2f;
        if (!o.help.empty()) {
            {   // STEADYROWS: the first sentence, selected or not (the whole text: the box under the list)
                std::string s = FirstSentence(o.help); const float p2 = Fit(fb, spx, sumW - (lx - ix0), s, 0.92f);
                Text(dl, fb, p2, lx, yy, sel ? P.help : A(P.dim, 235), s);
                yy += spx * 1.32f;
            }
        }
        // ---- button grid (2 columns) for a segmented choice: the chosen one is a cinnabar tile with a gold edge
        if (o.segmented) {
            yy += px * 0.3f;
            const int cnt = (int)o.choiceLabels.size();
            const float gw = (ix1 - lx - segGap) * 0.5f;
            for (int k = 0; k < cnt; ++k) {
                const float bx0 = lx + (k % 2) * (gw + segGap), by0 = yy + (k / 2) * (segH + segGap), bx1 = bx0 + gw, by1 = by0 + segH;
                const bool on = k == o.choiceIndex, foc = sel && k == (o.focusIndex >= 0 ? o.focusIndex : o.choiceIndex);
                if (foc) {   // the D-pad highlight: an ivory ring just outside the button (A picks it)
                    dl->AddRect(ImVec2(bx0 - 4, by0 - 4), ImVec2(bx1 + 4, by1 + 4), P.ivory, 3.f, 0, 2.5f);
                    if (!on) dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), Mix(P.ink, P.gold, 0.18f, 255), 2.f);
                }
                if (on) {
                    dl->AddRectFilledMultiColor(ImVec2(bx0, by0), ImVec2(bx1, by1), Mix(P.ink, P.card, P.tileMix, 255), Mix(P.ink, P.card, P.tileMix * 0.9f, 255), Mix(P.ink, P.card, P.tileMix * 0.85f, 255), Mix(P.ink, P.card, P.tileMix * 0.95f, 255));
                    dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), P.gold, 2.f, 0, 2.f);
                } else if (!foc) {
                    dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), A(P.ink, 215), 2.f);
                    dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), A(P.ivory, 60), 2.f, 0, 1.2f);
                } else {
                    dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), A(P.ivory, 60), 2.f, 0, 1.2f);
                }
                const bool note = k < (int)o.choiceNotes.size() && !o.choiceNotes[k].empty();
                std::string l1 = o.choiceLabels[k]; const float l1px = Fit(on ? ft : fb, px * 0.84f, gw - px * 0.6f, l1, 0.8f);
                const ImVec2 s1 = Size(on ? ft : fb, l1px, l1);
                const float ly = note ? by0 + segH * 0.12f : by0 + (segH - s1.y) * 0.5f;
                const bool lightT = on && Lum(Mix(P.ink, P.card, P.tileMix, 255)) > 0.55f;
                Text(dl, on ? ft : fb, l1px, bx0 + (gw - s1.x) * 0.5f, ly, lightT ? P.paperInk : on ? P.ivory : P.text, l1);
                if (note) {
                    std::string l2 = o.choiceNotes[k]; const float l2px = Fit(fb, px * 0.6f, gw - px * 0.6f, l2, 0.8f);
                    const ImVec2 s2 = Size(fb, l2px, l2);
                    Text(dl, fb, l2px, bx0 + (gw - s2.x) * 0.5f, by0 + segH * 0.58f, lightT ? A(P.paperInk, 175) : on ? P.gold : P.dim, l2);
                }
            }
        }
    }
    if (n == 0) Text(dl, fit, px, ix0, listTop + px * 0.3f, P.dim, "Nothing to set here right now");
    {   // STEADYROWS: the selected row's whole explanation, always in the same place (at most 3 lines)
        const float by0 = listBottom + px * 0.3f, by1 = fy1 - ip * 0.5f;
        Hair(dl, ix0, ix1, listBottom + px * 0.12f, 1.f, A(P.gold, 70));
        if (m.sel >= 0 && m.sel < n && !m.rows[m.sel].help.empty()) {
            const std::string h = Reflow(m.rows[m.sel].help);
            dl->PushClipRect(ImVec2(ix0, by0), ImVec2(ix1, by1), true);
            dl->AddText(fb, hpx, ImVec2(ix0, by0), P.help, h.c_str(), nullptr, helpWrap);
            dl->PopClipRect();
        }
    }
    if (first > 0 || last < n - 1) {   // more rows above / below: a thin rail with the visible part in gold, chevrons
        const float rx = cx1 - px * 0.32f, h = listBottom - listTop;
        const float t0 = listTop + h * first / (float)n, t1 = listTop + h * (last + 1) / (float)n;
        dl->AddRectFilled(ImVec2(rx, listTop), ImVec2(rx + 2, listBottom), A(P.ivory, 30));
        dl->AddRectFilled(ImVec2(rx - 1, t0), ImVec2(rx + 3, t1), P.gold, 2.f);
        const float mx = (ix0 + ix1) * 0.5f, s = px * 0.22f;
        if (first > 0) dl->AddTriangleFilled(ImVec2(mx, listTop - s * 1.5f), ImVec2(mx + s, listTop - s * 0.4f), ImVec2(mx - s, listTop - s * 0.4f), A(P.gold, 200));
        if (last < n - 1) { const float yb = listBottom - s * 0.2f; dl->AddTriangleFilled(ImVec2(mx - s, yb), ImVec2(mx + s, yb), ImVec2(mx, yb + s * 1.1f), A(P.gold, 200)); }
    }

    // ---- footer: what the buttons do, in spaced capitals (+ the config key of the selected row, faint)
    const float fy = bottom + footH * 0.40f, fpx = px * 0.6f;
    float x = M + px * 0.1f;
    struct Hint { const char* k1; const char* k2; const char* what; };
    for (const Hint& hn : { Hint{"+", nullptr, "CHOOSE"}, Hint{"A", nullptr, "CHANGE"}, Hint{"Y", nullptr, "UNDO"}, Hint{"LB", "RB", "SECTION"}, Hint{"B", nullptr, "CLOSE"} }) {
        x += Button(dl, fb, small, x, fy, hn.k1) + px * 0.15f;
        if (hn.k2) x += Button(dl, fb, small, x, fy, hn.k2) + px * 0.15f;
        x += px * 0.15f;
        x = Tracked(dl, fb, fpx, x, fy - fpx * 0.62f, P.dim, hn.what, track) + px * 0.95f;
    }
    if (!m.key.empty()) {
        std::string k = m.key; const float kpx = Fit(fit, small * 0.9f, W - M - x - px * 0.3f, k, 0.8f);
        const ImVec2 ts = Size(fit, kpx, k);
        if (ts.x < W - M - x) Text(dl, fit, kpx, W - M - ts.x, fy - ts.y * 0.5f, P.faint, k);
    }
}

void DrawNotice(ImDrawList* dl, float W, float H, float px, const Theme& t, const std::string& text, const Fonts& fn) {
    SetPalette(t);
    ImFont* fb = fn.body ? fn.body : ImGui::GetFont(); ImFont* ft = fn.title ? fn.title : fb;
    std::vector<std::string> lines;
    { size_t a0 = 0; while (true) { size_t e = text.find('\n', a0); lines.push_back(text.substr(a0, e == std::string::npos ? e : e - a0)); if (e == std::string::npos) break; a0 = e + 1; } }
    const float hPx = px * 1.4f, bPx = px * 1.0f, gap = px * 0.42f, M = px * 1.6f;
    float wMax = 0, hSum = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        const ImVec2 sz = (i ? fb : ft)->CalcTextSizeA(i ? bPx : hPx, 1e9f, 0.f, lines[i].c_str());
        wMax = (std::max)(wMax, sz.x); hSum += (i ? bPx + gap : hPx + gap * 2.2f);
    }
    const float bw = (std::min)(W - px, wMax + M * 2.4f), bh = hSum + M * 1.6f, x0 = (W - bw) * 0.5f, y0 = (H - bh) * 0.5f;
    dl->AddRectFilled(ImVec2(x0 + 4, y0 + 8), ImVec2(x0 + bw + 4, y0 + bh + 8), A(P.shade, 120), px * 0.4f);
    Panel(dl, x0, y0, x0 + bw, y0 + bh, px, 245, px * 0.4f);
    float yy = y0 + M * 0.85f;
    for (size_t i = 0; i < lines.size(); ++i) {
        ImFont* f = i ? fb : ft; const float lp = i ? bPx : hPx;
        std::string s = lines[i]; const float p2 = Fit(f, lp, bw - M * 1.5f, s, 0.7f);
        const ImVec2 sz = f->CalcTextSizeA(p2, 1e9f, 0.f, s.c_str());
        float lx = x0 + (bw - sz.x) * 0.5f;
        if (!i) {
            if (g_seals) { const float ss = lp * 0.82f; Seal(dl, nullptr, lx - ss - px * 0.45f, yy + lp * 0.55f - ss * 0.5f, ss, nullptr, 77u); }
            Text(dl, f, p2, lx, yy, P.ivory, s);
            if (g_brush) Brush(dl, x0 + bw * 0.5f - sz.x * 0.45f, x0 + bw * 0.5f + sz.x * 0.45f, yy + lp * 1.18f, px * 0.13f, A(P.gold, 200), 21u, 0.3f);
            yy += lp + gap * 2.2f;
        } else { Text(dl, f, p2, lx, yy, P.text, s); yy += lp + gap; }
    }
}

void DrawBanner(ImDrawList* dl, float W, float H, float px, const Theme& t, const std::string& text, const Fonts& fn) {
    SetPalette(t);
    ImFont* fb = fn.body ? fn.body : ImGui::GetFont();
    const float bpx = px * 0.7f, x0 = px * 0.4f, x1 = W - px * 0.4f, wrap = x1 - x0 - px * 1.6f;
    const ImVec2 sz = fb->CalcTextSizeA(bpx, 1e9f, wrap, text.c_str());
    const float y0 = px * 0.4f; float y1 = y0 + sz.y + px * 0.9f;
    const float headerBottom = HeaderBottom(px, t);
    if (y1 < headerBottom) y1 = headerBottom;
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), A(P.seal, 250), px * 0.25f);
    dl->AddRect(ImVec2(x0 + 5, y0 + 5), ImVec2(x1 - 5, y1 - 5), A(P.paper, 190), px * 0.18f, 0, 1.5f);
    dl->AddText(fb, bpx, ImVec2(x0 + px * 0.8f, y0 + (y1 - y0 - sz.y) * 0.5f), C(0xFFF8EC), text.c_str(), nullptr, wrap);
    (void)H;
}

} } }
