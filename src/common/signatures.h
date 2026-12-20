#pragma once
// Central table of every code/data location the mods use, located by AOB at runtime (no fixed RVAs),
// so a game update fails loudly in the log instead of patching the wrong bytes.
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "pe_image.h"

namespace opws {

enum class SigKind {
    Code,  // address = match + offset
    Rip,   // address = match + insnEnd + int32(match + dispOffset)   (RIP-relative operand target)
};

struct SigDef {
    const char* name;
    const char* aob;
    SigKind kind;
    int offset;      // Code: byte offset of the address of interest inside the match
    int dispOffset;  // Rip: offset of disp32 inside the match
    int insnEnd;     // Rip: offset where the referencing instruction ends
    uint32_t knownRva;  // RVA in Steam build 4402468, asserted by the offline test (a game update that
                        // moves code fails the test until the table is updated); never used to patch
    const char* note;
};

struct SigResult {
    const SigDef* def = nullptr;
    uint8_t* base = nullptr;     // image base the result was resolved against
    uint8_t* address = nullptr;  // resolved address (nullptr on failure)
    size_t matches = 0;          // 0 = not found, >1 = ambiguous
    uint32_t rva() const { return address ? static_cast<uint32_t>(address - base) : 0; }
    bool ok() const { return address != nullptr && matches == 1; }
};

const std::vector<SigDef>& AllSignatures();
const SigDef* FindSigDef(const std::string& name);

// Resolves one signature inside the image's code section (never scans protector sections).
SigResult Resolve(const ImageInfo& img, const SigDef& def);

}  // namespace opws
