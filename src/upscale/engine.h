#pragma once
// Engine globals and object layouts the mod reads (Steam build 4402468; every address comes from a signature in
// src/common/signatures.cpp, every offset is asserted by tests/tests.cpp --exe where the code shows it).
#include <d3d11.h>

#include <cstddef>
#include <cstdint>

#include "cmdbuf.h"

namespace opwsu {

namespace layout {
// Scene view objects (FUN_1401B46F0 builds a 0x250-byte constant block from obj+0x28; fields after it).
// Matrices: 16 floats, row-major, clip = M * [p, 1].
constexpr size_t kViewProj = 0x68;          // projection (view A: jittered)
constexpr size_t kViewViewProj = 0xA8;      // ViewProj of this frame
constexpr size_t kViewInvViewProj = 0x168;  // inverse(ViewProj)
constexpr size_t kViewPrevViewProj = 0x1B8; // ViewProj of the previous frame (until the end-of-frame copy)
constexpr size_t kViewCamera = 0x280;       // camera object pointer
constexpr size_t kViewFullSize = 0x288;     // int2
constexpr size_t kViewRenderSize = 0x290;   // int2 (viewport of the scene passes)
constexpr size_t kViewScale = 0x298;        // float
// Camera object.
constexpr size_t kCamNear = 0x108, kCamFar = 0x10C, kCamReverseZ = 0x110;
// Jitter block (taa.jitter): jx, jy (NDC), then:
constexpr size_t kJitPrev = 0x08, kJitCounter = 0x10, kJitHistory16f = 0x24, kJitEnable = 0x26, kJitReset = 0x28,
                 kJitReset2 = 0x29;
// Engine texture object: +0x10 ID3D11Resource (Texture2D), +0x18 SRV, +0x20 UAV, +0x30/+0x34 width/height.
constexpr size_t kTexResource = 0x10;
constexpr size_t kTexObjectStride = 0x60;  // the two TAA history objects
// Jitter block offsets used by Phase 4: +0x34 current scale (composite.scale), +0x38 previous scale (advanced by the
// composite's tail; the TAA reprojects its history with it).
constexpr size_t kJitScale = 0x34, kJitPrevScale = 0x38;
// Recorder object (*[rdx] of the TAA call): +0x08 current command buffer (CmdBuf).
constexpr size_t kRecorderCmdBuf = 0x08;
}  // namespace layout

struct EngineRefs {
    // Phase 0/1
    const float* gpuMinMs = nullptr;
    const float* gpuMaxMs = nullptr;
    const float* rhiMs = nullptr;
    float* scale = nullptr;
    const uint8_t* dynresEnabled = nullptr;
    const int32_t* targetFps = nullptr;
    const uint32_t* fullSize = nullptr;    // [w, h]
    const uint32_t* renderSize = nullptr;  // [w, h] (the jitter is divided by this)
    ID3D11Device* const* device = nullptr;
    ID3D11DeviceContext* const* context = nullptr;
    // Phase 2 (nullptr when unresolved: validation unavailable)
    const uint8_t* viewA = nullptr;
    const uint8_t* viewB = nullptr;
    const uint8_t* jitter = nullptr;
    const uint8_t* depthTex = nullptr;  // engine texture object of the depth target
    const int32_t* aaMode = nullptr;
    const uint8_t* taaSkip = nullptr;   // TAA call skipped while nonzero
    GrowFn grow = nullptr;
    // Phase 3
    const uint8_t* history = nullptr;     // 2 engine texture objects, kTexObjectStride apart
    const uint8_t* historyIdx = nullptr;  // byte: this frame's output object once the TAA pass ran
    // Phase 4 (nullptr when unresolved: upscaling modes unavailable, native AA only)
    uint8_t* compositeCall = nullptr;   // E8 to the composite thunk (LDR -> main colour target)
    float* compositeScale = nullptr;    // 0x140A685DC: scale the composite tests (1.0 > s: bilinear subrect upscale)
    void* const* ldr = nullptr;         // engine texture object written by the tonemap (also a G-buffer target)
    uint8_t* jitterMask = nullptr;      // "and ebx,imm8" of the jitter generator (Halton phase mask, 7 = 8 phases)
    // Phase 5 (each nullptr when unresolved: that feature is off, nothing else)
    void* const* recorderSlot = nullptr;  // 0x14077D500: the frame's main recorder (every scene pass and the composite
                                          // record into *slot; worker sub-lists are spliced into it in order)
    uint8_t* cellLineUpload = nullptr;    // E8 FUN_14044D830(cb object, &recorder, CellLineParam copy, 0x60)
    uint8_t* cellLineDirty = nullptr;     // byte: forces the CellLine constants to be recomputed and uploaded
    NodeFn drawIndexedExec = nullptr;     // executor of the TAA's DrawIndexed node (payload +0x10 start, +0x14 count)
    NodeFn unbindExec = nullptr;          // executor of the SRV-unbind node the TAA records right after its draw
    const uint32_t* taaIndexCount = nullptr;  // index count of the TAA's full-screen draw
    uint8_t* samplerBank = nullptr;       // 0x140A6BAD0: {filter, aniso, bias, pad}, then 27 x {sampler*, ?}
    uint8_t* samplerRebuildJmp = nullptr; // E9 FUN_1404876F0 at the end of the options-menu sampler rebuild
    uint8_t* passCalls[4] = {};           // E8 sites inside the scene recorder used as GPU timing points
};

namespace layout {
// CellLineParam (0x60 bytes): +0x50 float2 thickness scale (render size / 1920x1080), +0x58 TAA thickness multiplier.
constexpr size_t kCellLineSize = 0x60, kCellLineThickness = 0x50, kCellLineTaaMul = 0x58;
constexpr size_t kBankSlots = 0x10, kBankSlotStride = 0x10;
constexpr int kBankSlotCount = 27;
}  // namespace layout

}  // namespace opwsu
