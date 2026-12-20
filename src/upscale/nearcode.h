#pragma once
// Redirection of rel32 call/lea operands in the game image to functions of this DLL. A rel32 only reaches +-2 GB,
// so each redirection goes through a 14-byte absolute jump placed in a page allocated near the image.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace opwsu {

class NearPage {
public:
    // Allocates one executable page within reach of [lo, hi). Returns false if no free page was found.
    bool Init(const uint8_t* lo, const uint8_t* hi);
    // Writes `jmp [rip+0]; dq target` and returns its address (nullptr when the page is full or not initialized).
    uint8_t* AddJump(const void* target);
    // Stores a pointer to `target` (for a redirected `call [rip+disp]`) and returns the slot's address.
    uint8_t* AddPointer(const void* target);
    // A call probe for a redirected `call rel32`: saves the argument and scratch registers (rcx, rdx, r8-r11, rax,
    // xmm0-xmm5), calls probe(id), restores them and jumps to `target`. The callee then runs exactly as if called
    // directly (same arguments, stack arguments and return address), whatever its signature.
    using ProbeFn = void (*)(uint32_t id);
    uint8_t* AddProbe(const void* target, ProbeFn probe, uint32_t id);
    // Copies `code` (position-dependent: built for the address NextAddress() returns) and returns its address.
    uint8_t* AddCode(const std::vector<uint8_t>& code);
    uint8_t* NextAddress() const { return page_ ? page_ + used_ : nullptr; }

private:
    uint8_t* page_ = nullptr;
    size_t used_ = 0;
};

// Phase 6b LOD cave, placed at `cave`: sqrtps xmm4,xmm4; subps xmm4,xmm3; mov rcx,k4; mulps xmm4,[rcx];
// maxps xmm4,[rax]; jmp resume. `k4` must be 16-byte aligned (4 equal floats). Empty when `resume` is out of reach.
std::vector<uint8_t> DistanceScaleCave(const uint8_t* cave, const uint8_t* resume, const float* k4);

// Phase 7a: a `call qword ptr [rax+disp32]` replaced by `call cave; nop`. The cave makes the same call (rcx, rdx,
// r8, r9 untouched), then calls after() and returns. Position independent.
std::vector<uint8_t> CallThenNotifyCave(uint32_t disp, void (*after)());

// Target of the rel32 operand of the instruction at `insn` (disp32 at insn+dispOffset, instruction length insnLen).
uint8_t* Rel32Target(const uint8_t* insn, size_t dispOffset, size_t insnLen);

// Rewrites that rel32 so it reaches `newTarget`, only if it currently reaches `expectTarget`. Returns false (and
// changes nothing) otherwise or when out of range.
bool RedirectRel32(uint8_t* insn, size_t dispOffset, size_t insnLen, const void* expectTarget, const void* newTarget);

}  // namespace opwsu
