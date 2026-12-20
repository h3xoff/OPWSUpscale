#include "hudraster.h"

#include <algorithm>
#include <cctype>

#include "font8x8.h"

namespace opwsu::hud {

namespace {

int Chars(const std::string& s) { return static_cast<int>(s.size()); }

void AddRun(Layout& l, int x, int y, const std::string& text, Tone tone) {
    if (!text.empty()) l.runs.push_back({x, y, text, tone});
}

void Fill(Image& img, int x0, int y0, int w, int h, uint32_t px) {
    const int x1 = std::min(x0 + w, img.w), y1 = std::min(y0 + h, img.h);
    x0 = std::max(x0, 0), y0 = std::max(y0, 0);
    if (x1 <= x0 || y1 <= y0) return;
    for (int y = y0; y < y1; ++y)
        std::fill(img.px.begin() + static_cast<ptrdiff_t>(y) * img.w + x0,
                  img.px.begin() + static_cast<ptrdiff_t>(y) * img.w + x1, px);
}

constexpr const char* kCornerNames[] = {"TopLeft", "TopRight", "BottomLeft", "BottomRight"};

}  // namespace

const uint8_t* Glyph(char c) {
    if (c < kFontFirst || c > kFontLast) c = '?';
    return kFont8x8[c - kFontFirst];
}

Tone ToneOfState(std::string_view state) {
    if (state == "ON") return Tone::On;
    if (state == "OFF") return Tone::Off;
    if (state.empty() || state == "unavailable") return Tone::Dim;
    return Tone::Value;
}

Layout LayoutPanel(const PanelModel& m) {
    Layout l;
    int keyW = 0, labelW = 0;
    for (const Section& s : m.sections)
        for (const Entry& e : s.entries) {
            keyW = std::max(keyW, Chars(e.key));
            labelW = std::max(labelW, Chars(e.label));
        }
    const int labelX = kPad + kIndent + keyW * kGlyph + kColumnGap;
    const int stateX = labelX + labelW * kGlyph + kColumnGap;
    int right = kPad + Chars(m.title) * kGlyph + (m.hint.empty() ? 0 : kColumnGap + Chars(m.hint) * kGlyph);
    int y = kPad;
    AddRun(l, kPad, y, m.title, Tone::Text);
    const int hintRun = m.hint.empty() ? -1 : static_cast<int>(l.runs.size());
    AddRun(l, 0, y, m.hint, Tone::Dim);  // x once the width is known
    y += kLineHeight;
    bool anyRow = false;
    for (const Section& s : m.sections) {
        if (s.entries.empty()) continue;  // a header with nothing under it reads as a broken panel
        anyRow = true;
        y += kSectionGap;
        AddRun(l, kPad, y, s.header, Tone::Accent);
        right = std::max(right, kPad + Chars(s.header) * kGlyph);
        y += kLineHeight;
        for (const Entry& e : s.entries) {
            AddRun(l, kPad + kIndent, y, e.key, Tone::Text);
            AddRun(l, labelX, y, e.label, Tone::Text);
            AddRun(l, stateX, y, e.state, ToneOfState(e.state));
            right = std::max(right, e.state.empty() ? labelX + Chars(e.label) * kGlyph : stateX + Chars(e.state) * kGlyph);
            y += kLineHeight;
        }
    }
    if (!anyRow && !m.sections.empty()) {  // every mod reports no row: say so instead of an empty box
        y += kSectionGap;
        AddRun(l, kPad, y, kNoRowsNote, Tone::Dim);
        right = std::max(right, kPad + Chars(kNoRowsNote) * kGlyph);
        y += kLineHeight;
    }
    if (!m.footer.empty()) {
        y += kSectionGap;
        AddRun(l, kPad, y, m.footer, Tone::Dim);
        right = std::max(right, kPad + Chars(m.footer) * kGlyph);
        y += kLineHeight;
    }
    l.w = right + kPad;
    l.h = y - (kLineHeight - kGlyph) + kPad;  // no line spacing under the last line
    if (hintRun >= 0) l.runs[static_cast<size_t>(hintRun)].x = l.w - kPad - Chars(m.hint) * kGlyph;
    return l;
}

Layout LayoutToast(const ToastModel& t) {
    Layout l;
    int x = kToastPad;
    const std::string label = t.label + ": ";
    AddRun(l, x, kToastPad, label, Tone::Text);
    x += Chars(label) * kGlyph;
    AddRun(l, x, kToastPad, t.state, ToneOfState(t.state));
    x += Chars(t.state) * kGlyph;
    if (!t.key.empty()) {
        const std::string key = " (" + t.key + ")";
        AddRun(l, x, kToastPad, key, Tone::Dim);
        x += Chars(key) * kGlyph;
    }
    l.w = x + kToastPad;
    l.h = kToastPad * 2 + kGlyph;
    return l;
}

Rgb ColorOf(Tone t) {
    switch (t) {
        case Tone::Text: return {235, 235, 235};
        case Tone::Dim: return {150, 150, 160};
        case Tone::Accent: return {96, 160, 230};
        case Tone::On: return {96, 214, 120};
        case Tone::Off: return {140, 140, 140};
        case Tone::Value: return {240, 184, 64};
    }
    return {235, 235, 235};
}

uint32_t PackPixel(Rgb c, bool bgra) {
    const uint32_t r = c.r, g = c.g, b = c.b;
    return bgra ? (b | g << 8 | r << 16 | 0xFF000000u) : (r | g << 8 | b << 16 | 0xFF000000u);
}

void Rasterize(const Layout& l, int scale, bool bgra, Image* out) {
    scale = std::clamp(scale, 1, 4);
    Image& img = *out;
    img.w = std::max(l.w, 0) * scale;
    img.h = std::max(l.h, 0) * scale;
    img.px.assign(static_cast<size_t>(img.w) * static_cast<size_t>(img.h), PackPixel(kBackground, bgra));
    if (!img.w || !img.h) return;
    const uint32_t border = PackPixel(ColorOf(Tone::Accent), bgra);
    Fill(img, 0, 0, img.w, scale, border);
    Fill(img, 0, img.h - scale, img.w, scale, border);
    Fill(img, 0, 0, scale, img.h, border);
    Fill(img, img.w - scale, 0, scale, img.h, border);
    for (const Run& run : l.runs) {
        const uint32_t ink = PackPixel(ColorOf(run.tone), bgra);
        for (size_t i = 0; i < run.text.size(); ++i) {
            const uint8_t* g = Glyph(run.text[i]);
            const int gx = run.x + static_cast<int>(i) * kGlyph;
            for (int row = 0; row < kGlyph; ++row)
                for (int col = 0; col < kGlyph; ++col)
                    if (g[row] >> col & 1) Fill(img, (gx + col) * scale, (run.y + row) * scale, scale, scale, ink);
        }
    }
}

std::optional<Corner> ParseCorner(std::string_view text) {
    std::string s;  // spaces ignored: "Top Left" works too
    for (const char c : text)
        if (c != ' ' && c != '\t') s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (int i = 0; i < 4; ++i) {
        std::string n = kCornerNames[i];
        std::transform(n.begin(), n.end(), n.begin(), [](char c) { return static_cast<char>(std::tolower(c)); });
        if (n == s) return static_cast<Corner>(i);
    }
    return std::nullopt;
}

const char* CornerName(Corner c) {
    const int i = static_cast<int>(c);
    return i >= 0 && i < 4 ? kCornerNames[i] : "?";
}

int AutoScale(uint32_t backBufferHeight) {
    return std::clamp(static_cast<int>((backBufferHeight + 270) / 540), 1, 4);
}

int ResolveScale(int setting, uint32_t backBufferHeight) {
    return setting >= 1 && setting <= 4 ? setting : AutoScale(backBufferHeight);
}

Placement Place(Corner corner, int bbW, int bbH, int scale, int panelW, int panelH, int toastW, int toastH) {
    const int m = kMargin * scale, gap = kBoxGap * scale;
    const bool left = corner == Corner::TopLeft || corner == Corner::BottomLeft;
    const bool top = corner == Corner::TopLeft || corner == Corner::TopRight;
    const bool panel = panelW > 0 && panelH > 0, toast = toastW > 0 && toastH > 0;
    Placement p;
    if (panel) {
        p.panel = {left ? m : bbW - m - panelW, top ? m : bbH - m - panelH, panelW, panelH};
    }
    if (toast) {
        int y;
        if (top)
            y = panel ? p.panel.y + panelH + gap : m;
        else
            y = panel ? p.panel.y - gap - toastH : bbH - m - toastH;
        p.toast = {left ? m : bbW - m - toastW, y, toastW, toastH};
    }
    return p;
}

CopyBox ClipToBackBuffer(const Rect& r, int bbW, int bbH) {
    const int x0 = std::max(r.x, 0), y0 = std::max(r.y, 0);
    const int x1 = std::min(r.x + r.w, bbW), y1 = std::min(r.y + r.h, bbH);
    if (r.w <= 0 || r.h <= 0 || x1 <= x0 || y1 <= y0) return {};
    return {x0, y0, x0 - r.x, y0 - r.y, x1 - x0, y1 - y0};
}

void PanelVisibility::SceneRendered() {
    if (phase_ == Phase::WaitScene) phase_ = startupUs_ > 0 ? Phase::Startup : Phase::Done;
}

void PanelVisibility::ShowKeyPressed() {
    user_ = !Visible();
    phase_ = Phase::Done;
}

bool PanelVisibility::Update(int64_t frameUs, bool focus) {
    if (phase_ == Phase::Startup && focus) {
        elapsedUs_ += std::clamp<int64_t>(frameUs, 0, kMaxStepUs);
        if (elapsedUs_ >= startupUs_) phase_ = Phase::Done;
    }
    return Visible();
}

}  // namespace opwsu::hud
