#pragma once
// Guarded in-memory code/data writes. Never used on the exe file - only on the running image.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace opws {

// Writes `bytes` at `dst` only if the current bytes equal `expect` (when non-empty).
// Handles page protection and instruction-cache flush. Returns false (and writes nothing) otherwise.
bool PatchBytes(uint8_t* dst, const std::vector<uint8_t>& bytes, const std::vector<uint8_t>& expect = {});

// SEH-guarded memcpy, for reads and writes. Returns false on an access violation (dst may then be
// partly written).
bool SafeCopy(void* dst, const void* src, size_t n);

// Guarded write that does NOT change page protection: only for writable data (.data in OPWS.exe).
// Use PatchBytes for .text or .rdata.
template <typename T>
bool SafeWrite(T* dst, const T& value) {
    return SafeCopy(dst, &value, sizeof(T));
}

}  // namespace opws
