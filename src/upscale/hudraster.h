#pragma once
// The HUD's pure part (unit tested): what the panel and the toast say, where their text goes, their pixels, where
// they sit on the back buffer and when the panel shows. hud.cpp feeds it the mods' state and copies the pixels into
// the back buffer.
//
// Sizes are in units: one unit is one font pixel, drawn as scale x scale back-buffer pixels (integer scale 1-4).
// The look is opaque and simple: a dark solid box with a one-unit accent border, white text, state words coloured
// (ON green, OFF grey, values amber). No alpha, no fades.
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace opwsu::hud {

// ---- font ----
inline constexpr int kGlyph = 8;  // glyph cell and advance (units)
// The 8 rows of `c` (bit 0 = leftmost pixel); characters outside printable ASCII draw as '?'.
const uint8_t* Glyph(char c);

// ---- content ----
enum class Tone : uint8_t { Text, Dim, Accent, On, Off, Value };
// The colour of a state word: "ON" green, "OFF" grey, "unavailable" (or nothing) dim, anything else amber.
Tone ToneOfState(std::string_view state);

struct Entry {
    std::string key, label, state;  // "F10", "Upscaler", "ON"
    bool operator==(const Entry&) const = default;
};
struct Section {
    std::string header;  // "OPWSUpscale 1.0.0"
    std::vector<Entry> entries;
    bool operator==(const Section&) const = default;
};
struct PanelModel {
    std::string title;   // left of the first line: "OPWS mods"
    std::string hint;    // right of the first line: "Home: hide" (empty: none)
    std::vector<Section> sections;
    std::string footer;  // last line, dim (empty: none)
    bool operator==(const PanelModel&) const = default;
};
struct ToastModel {
    std::string label, state, key;  // "Upscaler mode", "Balanced", "F11"
    bool operator==(const ToastModel&) const = default;
};

// ---- layout (units) ----
inline constexpr int kPad = 6;          // text inset from the box edge (the border is inside it)
inline constexpr int kLineHeight = 11;  // glyph + 3 units of spacing
inline constexpr int kSectionGap = 5;   // extra space above each section and the footer
inline constexpr int kIndent = 8;       // entries are indented by one character under their section header
inline constexpr int kColumnGap = 16;   // two characters between the key, label and state columns
inline constexpr int kToastPad = 5;
inline constexpr int kMargin = 12;      // from the back buffer's edges
inline constexpr int kBoxGap = 6;       // between the panel and the toast

struct Run {
    int x = 0, y = 0;  // top-left of the first glyph
    std::string text;
    Tone tone = Tone::Text;
    bool operator==(const Run&) const = default;
};
struct Layout {
    int w = 0, h = 0;  // the whole box, border included
    std::vector<Run> runs;
};
// The panel: the title line, one block per section (header, then "<key>  <label>  <state>" rows with the three
// columns aligned across all sections), then the footer. A section without rows is left out; when no section has
// one, a dim kNoRowsNote line stands in for them.
inline constexpr const char* kNoRowsNote = "no feature hotkeys in use";
Layout LayoutPanel(const PanelModel& m);
// The toast: one line, the label in white, the state coloured, " (<key>)" dim.
Layout LayoutToast(const ToastModel& t);

// ---- pixels ----
struct Rgb {
    uint8_t r = 0, g = 0, b = 0;
};
inline constexpr Rgb kBackground{18, 18, 22};
Rgb ColorOf(Tone t);  // the border uses Accent
// One opaque pixel in the texture's memory order: R,G,B,A for the RGBA8 formats, B,G,R,A when bgra (the back
// buffer's format decides; the HUD texture always has the back buffer's format).
uint32_t PackPixel(Rgb c, bool bgra);

struct Image {
    int w = 0, h = 0;           // pixels
    std::vector<uint32_t> px;   // w * h, rows top-down, PackPixel order
};
// The box at `scale` (1-4): background, a one-unit border, the runs' glyphs. Glyph pixels outside the box are cut.
void Rasterize(const Layout& l, int scale, bool bgra, Image* out);

// ---- placement ----
enum class Corner : int { TopLeft, TopRight, BottomLeft, BottomRight };
std::optional<Corner> ParseCorner(std::string_view text);  // case-insensitive names as in CornerName
const char* CornerName(Corner c);

// [HUD] Scale=0 (auto): round(back buffer height / 540) within 1..4 (1080p -> 2, 1440p -> 3, 2160p -> 4).
int AutoScale(uint32_t backBufferHeight);
int ResolveScale(int setting, uint32_t backBufferHeight);  // setting 1-4 as is, anything else auto

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;  // back-buffer pixels; may lie partly outside it
    bool operator==(const Rect&) const = default;
};
struct Placement {
    Rect panel, toast;  // w = 0: not shown
};
// Both boxes at the same corner, `kMargin * scale` from its edges; the toast below the panel at the top corners and
// above it at the bottom ones (where the panel would be when the panel is hidden). Sizes in pixels, 0 = not shown.
Placement Place(Corner corner, int bbW, int bbH, int scale, int panelW, int panelH, int toastW, int toastH);

// The part of `r` inside a bbW x bbH back buffer: where it goes and which part of the image (w = 0: none).
struct CopyBox {
    int dstX = 0, dstY = 0, srcX = 0, srcY = 0, w = 0, h = 0;
    bool operator==(const CopyBox&) const = default;
};
CopyBox ClipToBackBuffer(const Rect& r, int bbW, int bbH);

// ---- when the panel shows ----
// The startup panel shows once the first 3D scene has rendered, for startupUs of time while the game window has
// focus. The show key toggles the panel at any time; pressing it ends the startup period either way.
class PanelVisibility {
public:
    static constexpr int64_t kMaxStepUs = 100'000;  // a frame counts at most this much (hitches, loading stalls)
    explicit PanelVisibility(int64_t startupUs) : startupUs_(startupUs) {}
    void SceneRendered();
    void ShowKeyPressed();
    // The startup period is running: the caller must say whether the game has focus (Update's `focus`).
    bool Counting() const { return phase_ == Phase::Startup; }
    // One frame of frameUs; returns whether the panel is shown.
    bool Update(int64_t frameUs, bool focus);
    bool Visible() const { return phase_ == Phase::Startup || user_; }

private:
    enum class Phase { WaitScene, Startup, Done };
    int64_t startupUs_ = 0, elapsedUs_ = 0;
    Phase phase_ = Phase::WaitScene;
    bool user_ = false;  // shown by the key
};

}  // namespace opwsu::hud
