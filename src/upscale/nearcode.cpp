#include "nearcode.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <vector>

#include "memory.h"

namespace opwsu {

namespace {
constexpr size_t kPage = 0x10000;  // one allocation-granularity block
constexpr size_t kJumpSize = 16;  // 14 bytes, padded for alignment
constexpr int64_t kReach = 0x7FF00000;

bool InRange(const uint8_t* from, const uint8_t* to) {
    const int64_t d = reinterpret_cast<intptr_t>(to) - reinterpret_cast<intptr_t>(from);
    return d > -kReach && d < kReach;
}
}  // namespace

bool NearPage::Init(const uint8_t* lo, const uint8_t* hi) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    // Search downward from the image first (the usual free space), then upward from its end.
    const uintptr_t loAddr = reinterpret_cast<uintptr_t>(lo);
    const uintptr_t hiAddr = reinterpret_cast<uintptr_t>(hi);
    const uintptr_t minAddr = std::max<uintptr_t>(reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress),
                                                  hiAddr > static_cast<uintptr_t>(kReach) ? hiAddr - kReach + gran : 0);
    const uintptr_t maxAddr = std::min<uintptr_t>(reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress),
                                                  loAddr + kReach - gran);
    for (int dir = 0; dir < 2 && !page_; ++dir) {
        uintptr_t a = dir == 0 ? (loAddr - gran) & ~(gran - 1) : (hiAddr + gran) & ~(gran - 1);
        while (!page_ && a >= minAddr && a <= maxAddr) {
            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) && mbi.State == MEM_FREE)
                page_ = static_cast<uint8_t*>(
                    VirtualAlloc(reinterpret_cast<void*>(a), kPage, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READ));
            a = dir == 0 ? a - gran : a + gran;
        }
    }
    return page_ && InRange(lo, page_) && InRange(hi, page_);
}

uint8_t* NearPage::AddJump(const void* target) {
    if (!page_ || used_ + kJumpSize > kPage) return nullptr;
    uint8_t* stub = page_ + used_;
    std::vector<uint8_t> bytes = {0xFF, 0x25, 0, 0, 0, 0};  // jmp qword ptr [rip+0]
    const uint64_t abs = reinterpret_cast<uint64_t>(target);
    bytes.insert(bytes.end(), reinterpret_cast<const uint8_t*>(&abs), reinterpret_cast<const uint8_t*>(&abs) + 8);
    if (!opws::PatchBytes(stub, bytes)) return nullptr;
    used_ += kJumpSize;
    return stub;
}

uint8_t* NearPage::AddPointer(const void* target) {
    if (!page_ || used_ + kJumpSize > kPage) return nullptr;
    uint8_t* slot = page_ + used_;
    const uint64_t abs = reinterpret_cast<uint64_t>(target);
    const std::vector<uint8_t> bytes(reinterpret_cast<const uint8_t*>(&abs), reinterpret_cast<const uint8_t*>(&abs) + 8);
    if (!opws::PatchBytes(slot, bytes)) return nullptr;
    used_ += kJumpSize;
    return slot;
}

uint8_t* NearPage::AddProbe(const void* target, ProbeFn probe, uint32_t id) {
    if (!page_ || !target || !probe) return nullptr;
    const auto u32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
    };
    const auto u64 = [](std::vector<uint8_t>& v, uint64_t x) {
        for (int i = 0; i < 8; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
    };
    // Entry: rsp = 8 mod 16. Seven pushes make it 0 mod 16; 0x80 more bytes keep it there for the call (0x20 shadow
    // space + six 16-byte xmm slots).
    std::vector<uint8_t> b = {
        0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x50, 0x41, 0x52, 0x41, 0x53,  // push rcx, rdx, r8, r9, rax, r10, r11
        0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00,                          // sub rsp, 0x80
    };
    for (int x = 0; x < 6; ++x) b.insert(b.end(), {0x0F, 0x11, static_cast<uint8_t>(0x44 | (x << 3)), 0x24,
                                                   static_cast<uint8_t>(0x20 + 0x10 * x)});  // movups [rsp+..], xmmX
    b.push_back(0xB9);  // mov ecx, id
    u32(b, id);
    b.insert(b.end(), {0x48, 0xB8});  // mov rax, probe
    u64(b, reinterpret_cast<uint64_t>(probe));
    b.insert(b.end(), {0xFF, 0xD0});  // call rax
    for (int x = 0; x < 6; ++x) b.insert(b.end(), {0x0F, 0x10, static_cast<uint8_t>(0x44 | (x << 3)), 0x24,
                                                   static_cast<uint8_t>(0x20 + 0x10 * x)});  // movups xmmX, [rsp+..]
    b.insert(b.end(), {0x48, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00,                        // add rsp, 0x80
                       0x41, 0x5B, 0x41, 0x5A, 0x58, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59,  // pop in reverse order
                       0xFF, 0x25, 0x00, 0x00, 0x00, 0x00});                            // jmp [rip+0]
    u64(b, reinterpret_cast<uint64_t>(target));
    const size_t size = (b.size() + 15) & ~static_cast<size_t>(15);
    if (used_ + size > kPage) return nullptr;
    uint8_t* stub = page_ + used_;
    if (!opws::PatchBytes(stub, b)) return nullptr;
    used_ += size;
    return stub;
}

uint8_t* NearPage::AddCode(const std::vector<uint8_t>& code) {
    const size_t size = (code.size() + 15) & ~static_cast<size_t>(15);
    if (!page_ || code.empty() || used_ + size > kPage) return nullptr;
    uint8_t* at = page_ + used_;
    if (!opws::PatchBytes(at, code)) return nullptr;
    FlushInstructionCache(GetCurrentProcess(), at, code.size());
    used_ += size;
    return at;
}

std::vector<uint8_t> CallThenNotifyCave(uint32_t disp, void (*after)()) {
    std::vector<uint8_t> b = {0x48, 0x83, 0xEC, 0x28,  // sub rsp,28h (entered at rsp = 8 mod 16, like the call site)
                              0xFF, 0x90, 0, 0, 0, 0,  // call [rax+disp32]
                              0x48, 0xB8};             // mov rax, imm64
    std::memcpy(&b[6], &disp, 4);
    const auto fn = reinterpret_cast<uintptr_t>(after);
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>(fn >> (8 * i)));
    static constexpr uint8_t kTail[] = {0xFF, 0xD0,              // call rax
                                        0x48, 0x83, 0xC4, 0x28,  // add rsp,28h
                                        0xC3};                   // ret
    b.insert(b.end(), std::begin(kTail), std::end(kTail));
    return b;
}

std::vector<uint8_t> DistanceScaleCave(const uint8_t* cave, const uint8_t* resume, const float* k4) {
    std::vector<uint8_t> b = {0x0F, 0x51, 0xE4,   // sqrtps xmm4,xmm4
                              0x0F, 0x5C, 0xE3,   // subps xmm4,xmm3
                              0x48, 0xB9};        // mov rcx, imm64
    const uint64_t k = reinterpret_cast<uint64_t>(k4);
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>(k >> (8 * i)));
    b.insert(b.end(), {0x0F, 0x59, 0x21,          // mulps xmm4,[rcx]
                       0x0F, 0x5F, 0x20,          // maxps xmm4,[rax]
                       0xE9});                    // jmp rel32
    const int64_t d = reinterpret_cast<intptr_t>(resume) - reinterpret_cast<intptr_t>(cave + b.size() + 4);
    if (!cave || !resume || (k & 15) || d <= INT32_MIN || d >= INT32_MAX) return {};
    const int32_t disp = static_cast<int32_t>(d);
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(static_cast<uint32_t>(disp) >> (8 * i)));
    return b;
}

uint8_t* Rel32Target(const uint8_t* insn, size_t dispOffset, size_t insnLen) {
    int32_t disp;
    std::memcpy(&disp, insn + dispOffset, sizeof(disp));
    return const_cast<uint8_t*>(insn) + insnLen + disp;
}

bool RedirectRel32(uint8_t* insn, size_t dispOffset, size_t insnLen, const void* expectTarget, const void* newTarget) {
    if (!insn || !newTarget || Rel32Target(insn, dispOffset, insnLen) != expectTarget) return false;
    const int64_t d = reinterpret_cast<intptr_t>(newTarget) - reinterpret_cast<intptr_t>(insn + insnLen);
    if (d <= INT32_MIN || d >= INT32_MAX) return false;
    const int32_t disp = static_cast<int32_t>(d);
    std::vector<uint8_t> now(insn + dispOffset, insn + dispOffset + 4);
    std::vector<uint8_t> bytes(reinterpret_cast<const uint8_t*>(&disp), reinterpret_cast<const uint8_t*>(&disp) + 4);
    return opws::PatchBytes(insn + dispOffset, bytes, now);
}

}  // namespace opwsu
