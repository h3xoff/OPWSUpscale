#pragma once
// Minimal helpers over a mapped PE image (the live game module, or a copy loaded from disk by the tests).
#include <cstdint>
#include <optional>
#include <string>

namespace opws {

struct Range {
    uint8_t* begin = nullptr;
    size_t size = 0;
};

struct ImageInfo {
    uint8_t* base = nullptr;
    uint64_t preferredBase = 0;
    uint32_t timeDateStamp = 0;
    Range code;  // first executable section (.text)
};

// Parses PE headers at `base`. Returns nullopt if headers are invalid.
std::optional<ImageInfo> DescribeImage(uint8_t* base);

// Range of the section with the given name (e.g. ".rdata"), or nullopt.
std::optional<Range> SectionRange(const ImageInfo& img, const char* name);

// Address of the import address table slot through which the image calls `function` of `dll` (names compared
// case-insensitively; by-name imports only), or nullptr. Works on the live image and on LoadImageFromDisk copies.
uint64_t* FindImportSlot(const ImageInfo& img, const char* dll, const char* function);

// Loads a PE file from disk into a freshly allocated buffer laid out by section VAs (no relocations,
// no imports). The buffer is owned by the caller (release with FreeLoadedImage).
std::optional<ImageInfo> LoadImageFromDisk(const std::wstring& path, std::string* error);
void FreeLoadedImage(ImageInfo& img);

}  // namespace opws
