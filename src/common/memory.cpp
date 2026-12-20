#include "memory.h"

#include <windows.h>

#include <cstring>

namespace opws {

bool SafeCopy(void* dst, const void* src, size_t n) {
    __try {
        std::memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool PatchBytes(uint8_t* dst, const std::vector<uint8_t>& bytes, const std::vector<uint8_t>& expect) {
    if (!dst || bytes.empty()) return false;
    if (!expect.empty()) {
        if (expect.size() != bytes.size()) return false;
        std::vector<uint8_t> cur(expect.size());
        if (!SafeCopy(cur.data(), dst, cur.size()) || cur != expect) return false;
    }
    DWORD old = 0;
    if (!VirtualProtect(dst, bytes.size(), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(dst, bytes.data(), bytes.size());
    DWORD ignored = 0;
    VirtualProtect(dst, bytes.size(), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), dst, bytes.size());
    return true;
}

}  // namespace opws
