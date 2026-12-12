// vrkit - colours and switches of the painted menu skin (vrkit_menu_skin). Fill one per game so the settings
// panel looks like the game's own interface. Defaults = "ink and paper" (Where Winds Meet): a night-ink panel,
// warm ivory lettering, muted gold lines, the selected row a strip of xuan paper with a cinnabar seal, jade for "On".
#pragma once

namespace vrkit { namespace menu {

struct Theme {
    // colours as 0xRRGGBB
    unsigned panel      = 0x141518;   // panel base (pine-soot ink)
    unsigned panelLift  = 0x2B2D33;   // glow at the top of the panel (set = panel for a flat one)
    unsigned panelShade = 0x060607;   // darkening towards the bottom and the sides
    unsigned title      = 0xF3ECDD;   // title, current page, values
    unsigned text       = 0xE4DCCB;   // row labels
    unsigned dim        = 0xA29C90;   // other pages, status line, control hints
    unsigned faint      = 0x625F58;   // dividers, config key, "off" switch
    unsigned help       = 0xD2C9B7;   // help text
    unsigned accent     = 0xCFA862;   // gold: frame, underlines, value bars, arrows
    unsigned accentDeep = 0x9C7A3E;   // darker gold (outer frame, glows)
    unsigned selected   = 0xE6DABF;   // the strip of paper behind the selected row
    unsigned selectedText = 0x1B1815; // ink lettering on that strip
    unsigned tag        = 0xB4382A;   // cinnabar: seals, "restart" tag, arrows on the paper strip
    unsigned jade       = 0x78C6A3;   // "On" on the dark panel
    unsigned jadeDeep   = 0x2C7656;   // "On" on the paper strip
    unsigned mist       = 0x8A96A3;   // the mountains in the lower left corner
    unsigned keyBox     = 0x26272B;   // controller-button glyphs
    unsigned keyText    = 0xF3ECDD;
    // painted skin 2026-12 layout: the selected page box and the chosen button are filled with `card` (tileMix of it
    // over the panel; dark or light lettering picked by brightness), the selected row is a tint of it (cardMix);
    // seals are `tag` with `sealInk` lines and letters
    unsigned card       = 0xB4382A;
    float cardMix = 0.30f, tileMix = 0.55f;
    unsigned sealInk    = 0xE6DABF;
    // shape
    enum Marker { Diamond, Circle, Square, None };
    Marker marker = Square;           // None = no seals (plain lines only)
    bool brushStreaks = true;         // brushed dividers, mountains and the fret corners of the frame
    bool italicNumbers = true;        // numbers and the status line in the italic face
    float titleScale = 1.38f;         // title size relative to fontPx
};

} }
