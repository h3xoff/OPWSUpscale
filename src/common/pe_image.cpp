#include "pe_image.h"

#include <windows.h>

#include <cstring>
#include <fstream>
#include <vector>

namespace opws {

namespace {
const IMAGE_NT_HEADERS64* NtHeaders(const uint8_t* base) {
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return nullptr;
    return nt;
}
}  // namespace

std::optional<ImageInfo> DescribeImage(uint8_t* base) {
    const auto* nt = NtHeaders(base);
    if (!nt) return std::nullopt;
    ImageInfo info;
    info.base = base;
    info.preferredBase = nt->OptionalHeader.ImageBase;
    info.timeDateStamp = nt->FileHeader.TimeDateStamp;

    // The game's code lives in the first executable section (.text; OPWS has no packer/protector).
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto& s = sec[i];
        if (!(s.Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        info.code.begin = base + s.VirtualAddress;
        info.code.size = s.Misc.VirtualSize ? s.Misc.VirtualSize : s.SizeOfRawData;
        return info;
    }
    return std::nullopt;
}

std::optional<Range> SectionRange(const ImageInfo& img, const char* name) {
    const auto* nt = NtHeaders(img.base);
    if (!nt || !name) return std::nullopt;
    char want[IMAGE_SIZEOF_SHORT_NAME] = {};
    std::strncpy(want, name, IMAGE_SIZEOF_SHORT_NAME);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto& s = sec[i];
        if (std::memcmp(s.Name, want, IMAGE_SIZEOF_SHORT_NAME) != 0) continue;
        return Range{img.base + s.VirtualAddress, s.Misc.VirtualSize ? s.Misc.VirtualSize : s.SizeOfRawData};
    }
    return std::nullopt;
}

std::optional<ImageInfo> LoadImageFromDisk(const std::wstring& path, std::string* error) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { if (error) *error = "cannot open file"; return std::nullopt; }
    std::vector<uint8_t> hdr(0x1000);
    f.read(reinterpret_cast<char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
    const auto* nt = NtHeaders(hdr.data());
    if (!nt) { if (error) *error = "not a PE32+ file"; return std::nullopt; }

    const uint32_t sizeOfImage = nt->OptionalHeader.SizeOfImage;
    auto* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, sizeOfImage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!buf) { if (error) *error = "VirtualAlloc failed"; return std::nullopt; }
    std::memcpy(buf, hdr.data(), (std::min)(hdr.size(), static_cast<size_t>(nt->OptionalHeader.SizeOfHeaders)));

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto& s = sec[i];
        const size_t n = (std::min)(static_cast<size_t>(s.SizeOfRawData),
                                    static_cast<size_t>(sizeOfImage - s.VirtualAddress));
        if (n == 0) continue;
        f.seekg(s.PointerToRawData);
        f.read(reinterpret_cast<char*>(buf + s.VirtualAddress), static_cast<std::streamsize>(n));
        if (!f) { VirtualFree(buf, 0, MEM_RELEASE); if (error) *error = "short read"; return std::nullopt; }
    }
    auto info = DescribeImage(buf);
    if (!info) { VirtualFree(buf, 0, MEM_RELEASE); if (error) *error = "bad headers"; }
    return info;
}

uint64_t* FindImportSlot(const ImageInfo& img, const char* dll, const char* function) {
    const auto* nt = NtHeaders(img.base);
    if (!nt) return nullptr;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0 || dir.Size == 0) return nullptr;
    for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(img.base + dir.VirtualAddress); d->Name; ++d) {
        if (_stricmp(reinterpret_cast<const char*>(img.base + d->Name), dll) != 0) continue;
        // names come from the lookup table (the IAT itself is overwritten with addresses once loaded)
        const uint32_t lookup = d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk;
        const auto* names = reinterpret_cast<const uint64_t*>(img.base + lookup);
        auto* slots = reinterpret_cast<uint64_t*>(img.base + d->FirstThunk);
        for (size_t i = 0; names[i]; ++i) {
            if (IMAGE_SNAP_BY_ORDINAL64(names[i])) continue;
            const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(img.base + (names[i] & 0x7FFFFFFF));
            if (std::strcmp(reinterpret_cast<const char*>(byName->Name), function) == 0) return &slots[i];
        }
    }
    return nullptr;
}

void FreeLoadedImage(ImageInfo& img) {
    if (img.base) VirtualFree(img.base, 0, MEM_RELEASE);
    img = {};
}

}  // namespace opws
