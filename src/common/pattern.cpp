#include "pattern.h"

#include <cstring>

namespace opws {

namespace {
int HexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
}  // namespace

std::optional<Pattern> ParsePattern(std::string_view text) {
    Pattern p;
    size_t i = 0;
    while (i < text.size()) {
        if (text[i] == ' ') { ++i; continue; }
        if (i + 1 >= text.size()) return std::nullopt;
        const char a = text[i], b = text[i + 1];
        if (i + 2 < text.size() && text[i + 2] != ' ') return std::nullopt;
        if (a == '?' && b == '?') {
            p.bytes.push_back(0);
            p.mask.push_back(false);
        } else {
            const int hi = HexNibble(a), lo = HexNibble(b);
            if (hi < 0 || lo < 0) return std::nullopt;
            p.bytes.push_back(static_cast<uint8_t>(hi << 4 | lo));
            p.mask.push_back(true);
        }
        i += 2;
    }
    bool anyFixed = false;
    for (bool m : p.mask) anyFixed |= m;
    if (p.bytes.empty() || !anyFixed) return std::nullopt;
    return p;
}

std::vector<const uint8_t*> Scan(const uint8_t* begin, size_t len, const Pattern& pat, size_t maxHits) {
    std::vector<const uint8_t*> hits;
    const size_t n = pat.size();
    if (n == 0 || len < n || maxHits == 0) return hits;

    // Anchor on the first fixed byte and let memchr do the heavy lifting.
    size_t anchor = 0;
    while (!pat.mask[anchor]) ++anchor;
    const uint8_t anchorByte = pat.bytes[anchor];

    const uint8_t* const last = begin + (len - n);  // last valid match start
    const uint8_t* cur = begin + anchor;
    while (cur <= last + anchor) {
        const size_t remaining = static_cast<size_t>(last + anchor - cur) + 1;
        cur = static_cast<const uint8_t*>(std::memchr(cur, anchorByte, remaining));
        if (!cur) break;
        const uint8_t* start = cur - anchor;
        bool ok = true;
        for (size_t k = 0; k < n; ++k) {
            if (pat.mask[k] && start[k] != pat.bytes[k]) { ok = false; break; }
        }
        if (ok) {
            hits.push_back(start);
            if (hits.size() >= maxHits) break;
        }
        ++cur;
    }
    return hits;
}

}  // namespace opws
