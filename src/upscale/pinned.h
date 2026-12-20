#pragma once
// Phase 6a: diagnostic locations pinned to Steam build 4402468 (PE timestamp 0x5DD2F17E), from the static analysis
// of the scene recorder FUN_1401AD560. Unlike the signature table they are RVAs, so each one is accepted only after
// its bytes check out in the running image: a call probe needs `E8 rel32` reaching the expected callee, a data
// address needs a known instruction whose RIP-relative operand reaches it. Anything else is skipped (logged), so a
// different build loses these diagnostics and nothing else. Pure: tested against the exe on disk.
#include <cstdint>
#include <vector>

#include "cpuprof.h"
#include "pe_image.h"

namespace opwsu::pinned {

constexpr uint32_t kBuildTimestamp = 0x5DD2F17E;

// A timing marker: the GPU work recorded from this call on is labelled `label` (until the next marker that runs).
struct Probe {
    const char* label;
    int pass;         // coarse pass it belongs to (passtimers::PassName)
    int repeats;      // > 1: the call runs in a loop (one label per run)
    uint32_t site;    // RVA of the E8 call
    uint32_t callee;  // RVA it must reach
};
const std::vector<Probe>& DetailProbes();

// The call the live experiments are applied at (render thread, every scene, after the environment apply and before
// the first reader of any overridden value).
constexpr Probe kExperimentsSite = {"experiments", 0, 1, 0x1AD990, 0x1B4260};

// Phase 6b. Right after the lighting constant buffer is snapshotted into the command list (E8 0x1ADDCE) and before
// the volumetric fog reads the shadow distance copy (0x1DBCFC from 0x1AEDD0): the engine's shadow distance goes back
// there, so a lowered distance shrinks the cascades and the shadow cutoff but not the fog's depth range.
constexpr Probe kShadowRestoreSite = {"shadow distance restore", 0, 1, 0x1ADDDA, 0x1B1800};

// LOD distance scale (measurement). CPU nodes: FUN_140475130 computes d = max(sqrt(d2) - radius, 0) with the 9 bytes
// at kLodCaveSite (sqrtps xmm4,xmm4; subps xmm4,xmm3; maxps xmm4,[rax]); a jmp to a cave multiplies d by k before
// the max (rcx and the flags are dead there). kLodContext = the 29 bytes from kLodContextRva that must match.
constexpr uint32_t kLodCaveSite = 0x475325;
constexpr uint32_t kLodContextRva = 0x475319;
inline constexpr uint8_t kLodContext[29] = {0xF3, 0x41, 0x0F, 0x10, 0x5A, 0x44, 0x0F, 0x14, 0xD8, 0x0F,
                                            0x14, 0xDA, 0x0F, 0x51, 0xE4, 0x0F, 0x5C, 0xE3, 0x0F, 0x5F,
                                            0x20, 0x0F, 0x11, 0xA4, 0x24, 0x88, 0x00, 0x00, 0x00};
// GPU instances: FUN_1401C0D40 maps the instance LOD element buffer (lea rcx at kInstMapLea, call at the site),
// fills one 0xAC-byte element per scene node (thresholds at +0x54), then unmaps it (lea at kInstUnmapLea).
constexpr Probe kInstMapSite = {"instance LOD map", 0, 1, 0x1C0F2B, 0x44D7E0};
constexpr uint32_t kInstMapLea = 0x1C0F24;
constexpr Probe kInstUnmapSite = {"instance LOD unmap", 0, 1, 0x1C10C1, 0x44D810};
constexpr uint32_t kInstUnmapLea = 0x1C10BA;

// Phase 7a CPU timeline probes (cpuprof). `pass` = the cpuprof::Stamp (or kYieldPass + cpuprof::Yield) it reports.
constexpr int kYieldPass = 100;
const std::vector<Probe>& CpuProbes();
// Phase 7b CPU savings. The GPU-timer spin (FUN_140455CD0) calls FUN_14044F6E0 (GetData, flags 0) at three sites;
// the hook re-implements that function, so its body must be exactly this (the context global's disp32 excepted).
constexpr uint32_t kQueryPollRva = 0x44F6E0;
constexpr uint8_t kQueryPollBody[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x0D, 0x6B, 0xD9, 0x32, 0x00,
                                      0x33, 0xDB, 0x48, 0x8B, 0x12, 0x89, 0x5C, 0x24, 0x20, 0x48, 0x8B, 0x01, 0xFF,
                                      0x90, 0xE8, 0x00, 0x00, 0x00, 0x85, 0xC0, 0x0F, 0x94, 0xC0, 0x48, 0x83, 0xC4,
                                      0x30, 0x5B, 0xC3};
constexpr uint32_t kGpuWaitSites[] = {0x455D12, 0x455D31, 0x455D52};
// Asset Manager loop: xor ecx,ecx; call FUN_14046FBA0 (SwitchToThread for ecx = 0).
constexpr Probe kAssetYieldSite = {"yield: Asset Manager", kYieldPass + cpuprof::kYieldAsset, 1, 0x50F11A, 0x46FBA0};

// GPU queue (0.10.0). After Present, FUN_140456560 reads slot R of the engine's 16-slot GPU-timer ring (stride 0x30:
// +0x00/+0x08 TIMESTAMP begin/end, +0x10 TIMESTAMP_DISJOINT, +0x28 pending flag): the call at kReadbackGateSite
// (GetData flags 0 on the disjoint, rdx = slot base + 0x10 + R * 0x30) decides; on true FUN_140455CD0 reads the three
// queries (spinning until ready) and R = (R + 1) & 15; on false (je 0x4569DF) R stays. W = (W + 1) & 15 before
// Present. The gate replaces that call; it is also the CPU timeline's "render: readback" stamp of that site.
constexpr Probe kReadbackGateSite = {"render: readback", cpuprof::kRReadbackStart, 1, 0x4568B8, 0x44F6E0};
constexpr uint32_t kReadbackReadCall = 0x4568DD, kReadbackReadFn = 0x455CD0;  // FUN_140455CD0(slot R, out)
constexpr uint32_t kRingStride = 0x30, kRingDisjoint = 0x10, kRingSlots = 16;
struct Bytes {
    uint32_t rva;
    uint8_t len;
    uint8_t bytes[16];
};
inline constexpr Bytes kReadbackGateBytes[] = {
    {0x4568BD, 8, {0x84, 0xC0, 0x0F, 0x84, 0x1A, 0x01, 0x00, 0x00}},          // test al,al; je 0x4569DF (skip)
    {0x456899, 10, {0x8B, 0xC1, 0x4C, 0x8D, 0x44, 0x24, 0x38, 0x48, 0x8B, 0x0D}},  // eax = R; r8 = rsp+38h; rcx = ..
    {0x4568A7, 14, {0x41, 0xB9, 0x10, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x14, 0x40, 0x48, 0xC1, 0xE2, 0x04}},  // r9d=16;
    {0x4568B5, 3, {0x48, 0x03, 0xD3}},                                        // rdx = R * 0x30 + rbx (slots + 0x10)
    {0x45680C, 6, {0x0F, 0x85, 0xCD, 0x01, 0x00, 0x00}},                      // skip byte set: jne 0x4569DF
    {0x456825, 6, {0x0F, 0x84, 0xB4, 0x01, 0x00, 0x00}},                      // slot R not pending: je 0x4569DF
    {0x456838, 2, {0x75, 0x5F}},                                              // W != R: jne 0x456899 (the gate)
    {0x45685A, 2, {0x75, 0x37}},                                              // ring full, slot ready: jne 0x456893
    {0x4567F2, 5, {0xFF, 0xC0, 0x83, 0xE0, 0x0F}},                            // W = (W + 1) & 15
    {0x4569C4, 5, {0xFF, 0xC0, 0x83, 0xE0, 0x0F}},                            // R = (R + 1) & 15
    {0x4567A8, 4, {0x48, 0x8D, 0x53, 0x08}},                                  // End(slot W + 8): end timestamp
    {0x4567B8, 4, {0x48, 0x8D, 0x53, 0x10}},                                  // End(slot W + 0x10): disjoint
    {0x4567D9, 4, {0xC6, 0x43, 0x28, 0x01}},                                  // slot W pending
    {0x456820, 5, {0x80, 0x7C, 0x3A, 0x28, 0x00}},                            // slot R pending?
};
// Every instruction that reads R (the gate may move R forward; the engine re-reads it after the gate's call).
inline constexpr uint32_t kRingReadReaders[] = {0x456812, 0x456867, 0x456893, 0x4568C5, 0x45698B, 0x4569BE};

// The checks InstallCpuSave relies on (also run against the exe by the tests).
bool GpuWaitBytesOk(const opws::ImageInfo& img);     // the poll body, its context global and the 3 calls
bool AssetYieldBytesOk(const opws::ImageInfo& img);  // xor ecx,ecx; call FUN_14046FBA0
// The checks the GPU queue's readback gate relies on (the build, the poll body, the readback's instruction shapes and
// branches, the ring globals). Independent of the CPU savings' redirections, so the install order does not matter.
bool ReadbackGateBytesOk(const opws::ImageInfo& img);

// Upscaler in-place output (0.10.0). FUN_1401AD560, AA mode 2: cmp [aa mode],2 / jne 0x1AFD0D (other modes: r9 = r14 as
// it was) at 0x1AFCA7; cmp [half gate],0 / jne 0x1AFCF4 (TAA call skipped) at 0x1AFCD3; the TAA call at 0x1AFCEF;
// then r14 = history + idx * 0x60 (0x1AFCF4..0x1AFD0C) and the post chain FUN_1401DFC20(.., &recorder, .., r9 =
// r14) at kPostInputSite. The chain keeps the object in rbp and uses only [rbp+30h]/[rbp+34h] (size) and three
// SRV binds; FUN_1401DF6D0 (r14) and FUN_1401E04A0 (rbx, until mov ebx,5 at 0x1E05AB) bind it once each. Every bind
// goes through FUN_140450AB0, which reads only [r8+18h] and copies that SRV pointer into the command list. The hook
// replaces r9, so these exact bytes are what makes a substituted object safe: each range is compared by FNV-1a
// (hashes of the Steam exe; the TAA call's rel32, patched by the TAA hook first, is skipped).
constexpr Probe kPostInputSite = {"post input", 0, 1, 0x1AFD13, 0x1DFC20};
struct HashedRange {
    uint32_t begin, end;          // [begin, end)
    uint32_t skipBegin, skipEnd;  // bytes left out (0, 0 = none)
    uint64_t fnv;
};
inline constexpr HashedRange kPostCallBlock = {0x1AFCA7, 0x1AFD18, 0x1AFCF0, 0x1AFCF4, 0xEA71287EDB73AB19ull};
inline constexpr HashedRange kPostConsumers[] = {
    {0x1DFC20, 0x1E0429, 0, 0, 0x1F29A23E930FD693ull},  // FUN_1401DFC20 (the post chain, up to its ret)
    {0x1DF6D0, 0x1DFC15, 0, 0, 0x81F524AB173218BFull},  // FUN_1401DF6D0 (exposure)
    {0x1E04A0, 0x1E05B0, 0, 0, 0xFFEBCD0F1EE9ACC7ull},  // FUN_1401E04A0 up to mov ebx,5 (the object is gone)
    {0x450AB0, 0x450B67, 0, 0, 0x6FD59A6DD9E642F9ull},  // FUN_140450AB0 (SRV bind recorder)
};
uint64_t Fnv1a(const uint8_t* p, size_t n, uint64_t h = 0xCBF29CE484222325ull);
uint64_t RangeHash(const opws::ImageInfo& img, const HashedRange& r);
// The call site block: the build, its hash, the call to FUN_1401DFC20, and the two globals (post.history_idx,
// post.history) its RIP-relative operands reach. Must run before the pass timers wrap the same call (frame.cpp
// installs the in-place hook first; the pass timers then chain through it).
bool PostInputBytesOk(const opws::ImageInfo& img);
// The four functions that receive the object (hashes).
bool PostConsumersOk(const opws::ImageInfo& img);

// Main thread: wait for the render thread's scene task (wrapped: a stamp before and after).
constexpr Probe kMainWaitSite = {"main: wait render scene", 0, 1, 0x51F1B8, 0x5A3E40};
// Scene task Run (FUN_14051C080): mov rax,[rcx]; call [rax+0C8h] (engine scene task FUN_14051D810). The 6-byte call
// at +3 becomes `call cave; nop` (cpuprof scene end).
constexpr uint32_t kSceneCallRva = 0x51C08D;
constexpr uint8_t kSceneCall[] = {0x48, 0x8B, 0x01, 0xFF, 0x90, 0xC8, 0x00, 0x00, 0x00};

// 0.11.0 environment-pass experiments and geometry statistics. Both calls are also detail probes (the same entries
// are in DetailProbes()); the mod wraps them after the probes are in place, so the probe still marks first.
//   0x1AEEE0: FUN_1401B0150(&recorder) - the depth prepass (its items recorded by FUN_1401C89C0).
//   0x1AEF2C: FUN_1401B06B0(&recorder) - G-buffer environment (bucket 5) then characters (bucket 7). Multi-thread
//             path when [st.mt] != 0 and [env.flat_count] > 100 (unsigned, 0x1B0721 / 0x1B0729): six jobs record
//             slices of the flat b5 array (FUN_1401C24A0 -> FUN_1401CDC20), joined inside the call; otherwise
//             FUN_1401C2410 walks the tree (-> FUN_1401CBF10). Bucket 7 always goes FUN_1401C25F0 -> FUN_1401CBF10.
//             Single exit (0x1B0C54 .. ret 0x1B0C80).
constexpr Probe kPrepassCall = {"depth prepass", 3, 1, 0x1AEEE0, 0x1B0150};
constexpr Probe kEnvPassCall = {"G-buffer environment", 3, 1, 0x1AEF2C, 0x1B06B0};
// FUN_140456550 (cmp [gpu.vendor],0x1002 / sete al / ret) and its only caller, in the prepass item recorder: true =
// the AMD branch, which skips ordinary items (not type-1, fade or instanced) farther than 30.0 (0x1C9D69..0x1C9DA7).
constexpr Probe kVendorCheckCall = {"vendor check", 0, 1, 0x1C96C4, 0x456550};
inline constexpr uint8_t kVendorCheckBody[14] = {0x81, 0x3D, 0x3E, 0x6B, 0x32, 0x00, 0x02,
                                                 0x10, 0x00, 0x00, 0x0F, 0x94, 0xC0, 0xC3};
constexpr uint32_t kAmdVendorId = 0x1002;
// Item recorder layout (FUN_1401CDC20 / FUN_1401CBF10 / FUN_1401C89C0), as the mod reads it:
//   node: +0 entry, +8 U32 cull-args index (written by the occlusion cull's CPU walk), +0x18 alternate IB
//   entry: +0 item, +8 F32 camera distance, +0xC U8 GPU-instanced, +0xD U8 its fade
//   item: +0x48 geometry (+4 bit 9: skinnable), +0x58 object CB data (+0xC4 F32 alpha, +0x110 bit 1 stencil),
//         +0x60 skin, +0x68 material (+8 technique: +8 U32 type), +0x70 U32 instance count, +0x78 instance data,
//         +0x98 (+0x28 F32 fade)
// The cull args object: cull.args + idx * 0x38, its ID3D11Buffer* at +0x10.
constexpr uint32_t kCullArgsStride = 0x38, kCullArgsBuffer = 0x10;
// (The AMD prepass distance and the multi-thread item threshold are drawsort::kAmdPrepassDistance and
// drawsort::kEnvMultiThreadMin.)
// FNV-1a over the file bytes (no relocations inside, no mod patch site inside).
inline constexpr HashedRange kEnvPassFn = {0x1B06B0, 0x1B0C4F, 0, 0, 0x96453EF6DB9DAA26ull};  // up to the b7 probe
inline constexpr HashedRange kEnvJobFn = {0x1C24A0, 0x1C255A, 0, 0, 0x5BC71C94F1370E2Dull};   // FUN_1401C24A0
inline constexpr HashedRange kEnvTreeFn = {0x1C2410, 0x1C249E, 0, 0, 0xE9D687C4005A0C58ull};  // FUN_1401C2410
inline constexpr HashedRange kCharFn = {0x1C25F0, 0x1C267E, 0, 0, 0x4D185FF15A094F5Dull};     // FUN_1401C25F0
inline constexpr HashedRange kArrayRecorderFn = {0x1CDC20, 0x1CEAC5, 0, 0, 0x48B12FCE215A2892ull};  // FUN_1401CDC20
inline constexpr HashedRange kTreeRecorderFn = {0x1CBF10, 0x1CCE22, 0, 0, 0x15A9831D59B58221ull};   // FUN_1401CBF10
inline constexpr HashedRange kFlatten = {0x1BFED9, 0x1BFEED, 0, 0, 0x384BF1046EE6408Full};  // array + count copy
inline constexpr HashedRange kNodeThunks = {0x44F940, 0x44FE5A, 0, 0, 0x50A3F533FE2716F8ull};  // node fns
// Literal instruction bytes (inside the hashed ranges, or the writers of cull.enabled).
inline constexpr Bytes kDirectDrawBytes[] = {
    {0x1C24DA, 9, {0x44, 0x38, 0x05, 0x00, 0x41, 0x8A, 0x00, 0x74, 0x16}},        // cmp [cull.enabled],r8b; je
    {0x1C24E3, 10, {0x8B, 0x05, 0xA7, 0x41, 0x8A, 0x00, 0x48, 0x6B, 0xD0, 0x38}},  // args = &args[idx] (x 0x38)
    {0x1C24ED, 7, {0x48, 0x8D, 0x05, 0xF4, 0x40, 0x8A, 0x00}},                     // lea rax,[cull.args]
    {0x1CBFDB, 5, {0x48, 0x83, 0x7D, 0x60, 0x00}},                                 // CBF10: args == NULL?
    {0x1CC019, 6, {0x0F, 0x85, 0xB9, 0x06, 0x00, 0x00}},                           // ... jne 0x1CC6D8 (culled)
    {0x1C0D09, 7, {0xC6, 0x05, 0xD1, 0x58, 0x8A, 0x00, 0x01}},                     // the culls set it to 1
    {0x1BED4A, 7, {0x40, 0x88, 0x35, 0x90, 0x78, 0x8A, 0x00}},                     // cleared every scene
};
inline constexpr Bytes kStateSortBytes[] = {
    {0x1B0721, 15, {0x84, 0xDB, 0x0F, 0x84, 0xF5, 0x03, 0x00, 0x00, 0x83, 0x3D, 0x30, 0x5E, 0x8B, 0x00, 0x64}},
};
// The checks each 0.11.0 feature relies on (also run against the exe by the tests).
bool DirectDrawBytesOk(const opws::ImageInfo& img);     // cull.enabled readers in the env-pass window + recorders
bool StateSortBytesOk(const opws::ImageInfo& img);      // the env pass, its job, the array recorder, the flatten
bool GeometryStatsBytesOk(const opws::ImageInfo& img);  // the node fn table
bool VendorCheckOk(const opws::ImageInfo& img);         // FUN_140456550, its only call, gpu.vendor

enum class Type : uint8_t { U8, U32, U64, F32, Ptr };
struct Data {
    const char* name;
    uint32_t rva;      // the global
    uint32_t insn;     // RVA of an instruction with a RIP-relative operand reaching it
    uint8_t insnLen;
    Type type;
};
const std::vector<Data>& AllData();
const Data* FindData(const char* name);

// True when the call at `site` is `E8 rel32` to `callee`.
bool CallMatches(const opws::ImageInfo& img, uint32_t site, uint32_t callee);
// True when the instruction's RIP-relative disp32 (anywhere in it) reaches the global.
bool DataMatches(const opws::ImageInfo& img, const Data& d);
// Verified address of a named global, or nullptr.
uint8_t* Address(const opws::ImageInfo& img, const char* name);

}  // namespace opwsu::pinned
