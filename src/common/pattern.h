#pragma once
// IDA-style byte pattern ("48 8B ?? 05") parsing and scanning.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace opws {

struct Pattern {
    std::vector<uint8_t> bytes;
    std::vector<bool> mask;  // true = byte must match, false = wildcard
    size_t size() const { return bytes.size(); }
};

// Returns std::nullopt for malformed input (odd tokens, non-hex, empty, all wildcards).
std::optional<Pattern> ParsePattern(std::string_view text);

// Finds up to `maxHits` matches of `pat` inside [begin, begin+len). Returns match addresses.
std::vector<const uint8_t*> Scan(const uint8_t* begin, size_t len, const Pattern& pat, size_t maxHits = 2);

}  // namespace opws
