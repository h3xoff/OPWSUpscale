#include "pinned.h"

#include <cstring>
#include <iterator>

namespace opwsu::pinned {

namespace {
constexpr int kShadows = 2, kGbuffer = 3, kLighting = 4;  // passtimers coarse passes

// FUN_14044F6E0 is exactly the GetData poll (the context global's disp32 excepted) and that global checks out.
bool PollBodyOk(const opws::ImageInfo& img) {
    if (!Address(img, "d3d.context")) return false;
    const uint8_t* poll = img.base + kQueryPollRva;
    for (size_t i = 0; i < sizeof(kQueryPollBody); ++i)
        if ((i < 9 || i > 12) && poll[i] != kQueryPollBody[i]) return false;  // 9..12: the context's disp32
    return true;
}
}  // namespace

// Recording order inside FUN_1401AD560 (and FUN_1401B06B0 for the two G-buffer bucket sites). Conditional calls are
// fine: a probe that does not run merges its time into the previous label. Labels shared by several sites (the
// cascade draws, the sky variants) are one label.
const std::vector<Probe>& DetailProbes() {
    static const std::vector<Probe> probes = {
        // shadows: per cascade (loop, ecx = cascade + 1): its instance-cull compute, then its clear + depth draws
        {"CSM cascade", kShadows, 4, 0x1ADF36, 0x1C1700},
        {"CSM draws", kShadows, 4, 0x1ADFAA, 0x44EA20},  // multithreaded path's depth clear
        {"CSM draws", kShadows, 4, 0x1AE467, 0x44EA20},  // single-threaded path's depth clear
        {"local-light shadows", kShadows, 1, 0x1AE61E, 0x47BC10},
        {"shadows end", kShadows, 1, 0x1AED1F, 0x450DB0},
        {"occlusion cull 1", kShadows, 1, 0x1AED54, 0x1C07C0},
        // G-buffer segment
        {"quarter-res mask", kGbuffer, 1, 0x1AED9E, 0x1DBAB0},
        {"fog froxels + clears", kGbuffer, 1, 0x1AEDD0, 0x1DB730},
        kPrepassCall,
        {"half-res depth", kGbuffer, 1, 0x1AEEF8, 0x1DAF20},
        {"Hi-Z", kGbuffer, 1, 0x1AEF00, 0x1DB0C0},
        {"occlusion cull 2", kGbuffer, 1, 0x1AEF24, 0x1C07C0},
        kEnvPassCall,
        {"G-buffer characters", kGbuffer, 1, 0x1B0C4F, 0x1C25F0},
        {"G-buffer end", kGbuffer, 1, 0x1B0C5B, 0x573D20},  // FUN_1401B06B0's cookie check: all paths meet there
        {"bucket 16", kGbuffer, 1, 0x1AF05C, 0x1C3470},
        {"G-buffer bucket 9", kGbuffer, 1, 0x1AF195, 0x1C2C20},
        {"ocean", kGbuffer, 1, 0x1AF276, 0x1D5460},
        {"G-buffer buckets 6+8", kGbuffer, 1, 0x1AF292, 0x1B0DA0},
        {"depth copy + velocity", kGbuffer, 1, 0x1AF29A, 0x1DAB40},
        {"decals", kGbuffer, 1, 0x1AF2E8, 0x1C2710},
        {"SSAO", kGbuffer, 1, 0x1AF353, 0x1DC520},
        // lighting segment
        {"clouds", kLighting, 1, 0x1AF36A, 0x1D4210},
        {"SSR", kLighting, 1, 0x1AF414, 0x1BA0C0},
        {"SSR end", kLighting, 1, 0x1AF425, 0x1B8910},
        {"light clustering", kLighting, 1, 0x1AF437, 0x1B8AE0},
        {"sun shadow mask", kLighting, 1, 0x1AF473, 0x1D1500},
        {"projected volumes", kLighting, 1, 0x1AF493, 0x1B5FD0},
        {"deferred lighting", kLighting, 1, 0x1AF5F5, 0x1D1B70},
        {"sky", kLighting, 1, 0x1AF62D, 0x1D3700},
        {"sky", kLighting, 1, 0x1AF63C, 0x1D2170},
        {"CellLine outlines", kLighting, 1, 0x1AF6D4, 0x1DCF80},
        {"fog composite", kLighting, 1, 0x1AF6EF, 0x1D4560},
        {"scene colour copy", kLighting, 1, 0x1AF73B, 0x1B5110},
        {"forward + transparent", kLighting, 1, 0x1AF803, 0x1C4200},
        {"depth of field", kLighting, 1, 0x1AFC43, 0x1DD750},
        {"motion blur", kLighting, 1, 0x1AFC9F, 0x1DE4B0},
    };
    return probes;
}

bool GpuWaitBytesOk(const opws::ImageInfo& img) {
    if (!PollBodyOk(img)) return false;
    for (const uint32_t s : kGpuWaitSites)
        if (!CallMatches(img, s, kQueryPollRva)) return false;
    return true;
}

bool AssetYieldBytesOk(const opws::ImageInfo& img) {
    const uint8_t* q = img.base + kAssetYieldSite.site;
    return q[-2] == 0x33 && q[-1] == 0xC9 && CallMatches(img, kAssetYieldSite.site, kAssetYieldSite.callee);
}

const std::vector<Probe>& CpuProbes() {
    using namespace cpuprof;
    // pass: cpuprof::Stamp, or kYieldPass + cpuprof::Yield
    static const std::vector<Probe> k = {
        {"render: Present task", kRPresentTask, 1, 0x51D75B, 0x5A3730},  // FUN_14051D750 (Present task) 1st call, ecx=0
        {"render: readback", kRReadbackStart, 1, 0x456853, 0x44F6E0},    // GPU-timer GetData, ring slot (after Present)
        kReadbackGateSite,                                                // GPU-timer GetData, frame slot
        {"render: readback end", kRReadbackEnd, 1, 0x4569F6, 0x44F590},  // after the readback and the event reset
        {"main: frame start", kMFrameStart, 1, 0x51EE12, 0x449B20},      // first call of the game loop's frame step
        {"main: game update", kMUpdateStart, 1, 0x51F183, 0x51F230},     // FUN_14051F230(engine, dt): the game update
        {"main: after update", kMUpdateEnd, 1, 0x51F198, 0x51AC10},      // the call right after it (queues Present)
        {"yield: readback", kYieldPass + kYieldReadback, 1, 0x456862, 0x46FBA0},  // render: GPU-timer ring full
        {"yield: Addon Manager", kYieldPass + kYieldAddon, 1, 0x510B59, 0x46FBA0},  // add-on loading thread loop
    };
    return k;
}

bool ReadbackGateBytesOk(const opws::ImageInfo& img) {
    // the poll the gate falls back to (FUN_14044F6E0: GetData flags 0, sete). Only its body: the three calls inside
    // FUN_140455CD0 may already be redirected by the CPU savings.
    if (img.timeDateStamp != kBuildTimestamp || !PollBodyOk(img)) return false;
    for (const auto& b : kReadbackGateBytes)
        if (std::memcmp(img.base + b.rva, b.bytes, b.len) != 0) return false;
    if (!CallMatches(img, kReadbackGateSite.site, kReadbackGateSite.callee) ||
        !CallMatches(img, kReadbackReadCall, kReadbackReadFn))
        return false;
    // the ring indices and slots, and every reader of R the gate's write must stay consistent with
    for (const char* name : {"gq.ring_w", "gq.ring_r", "gq.ring_slots", "gq.ring_disjoint"})
        if (!Address(img, name)) return false;
    if (Address(img, "gq.ring_disjoint") != Address(img, "gq.ring_slots") + kRingDisjoint) return false;
    for (const uint32_t insn : kRingReadReaders)
        if (!DataMatches(img, Data{"gq.ring_r", 0x77D030, insn, 6, Type::U32})) return false;
    return true;
}

uint64_t Fnv1a(const uint8_t* p, size_t n, uint64_t h) {
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

uint64_t RangeHash(const opws::ImageInfo& img, const HashedRange& r) {
    const uint8_t* p = img.base;
    if (r.skipBegin >= r.skipEnd) return Fnv1a(p + r.begin, r.end - r.begin);
    static constexpr uint8_t kZero[16] = {};  // skipped bytes hash as zeros
    uint64_t h = Fnv1a(p + r.begin, r.skipBegin - r.begin);
    h = Fnv1a(kZero, r.skipEnd - r.skipBegin, h);
    return Fnv1a(p + r.skipEnd, r.end - r.skipEnd, h);
}

namespace {
bool InCode(const opws::ImageInfo& img, const HashedRange& r) {
    const uint32_t lo = static_cast<uint32_t>(img.code.begin - img.base);
    return img.code.begin && r.begin >= lo && r.end <= lo + img.code.size && r.begin < r.end &&
           (r.skipBegin >= r.skipEnd || (r.skipBegin >= r.begin && r.skipEnd <= r.end && r.skipEnd - r.skipBegin <= 16));
}
bool HashOk(const opws::ImageInfo& img, const HashedRange& r) { return InCode(img, r) && RangeHash(img, r) == r.fnv; }
}  // namespace

bool PostInputBytesOk(const opws::ImageInfo& img) {
    return img.timeDateStamp == kBuildTimestamp && HashOk(img, kPostCallBlock) &&
           CallMatches(img, kPostInputSite.site, kPostInputSite.callee) && Address(img, "post.history_idx") &&
           Address(img, "post.history");
}

namespace {
bool LiteralsOk(const opws::ImageInfo& img, const Bytes* b, size_t n) {
    const uint32_t lo = static_cast<uint32_t>(img.code.begin - img.base);
    for (size_t i = 0; i < n; ++i)
        if (!img.code.begin || b[i].rva < lo || b[i].rva + b[i].len > lo + img.code.size ||
            std::memcmp(img.base + b[i].rva, b[i].bytes, b[i].len) != 0)
            return false;
    return true;
}
}  // namespace

bool DirectDrawBytesOk(const opws::ImageInfo& img) {
    if (img.timeDateStamp != kBuildTimestamp) return false;
    for (const HashedRange* r : {&kEnvPassFn, &kEnvJobFn, &kEnvTreeFn, &kCharFn, &kArrayRecorderFn, &kTreeRecorderFn})
        if (!HashOk(img, *r)) return false;
    return LiteralsOk(img, kDirectDrawBytes, std::size(kDirectDrawBytes)) && Address(img, "cull.enabled") &&
           Address(img, "st.gpu_cull");
}

bool StateSortBytesOk(const opws::ImageInfo& img) {
    if (img.timeDateStamp != kBuildTimestamp) return false;
    for (const HashedRange* r : {&kEnvPassFn, &kEnvJobFn, &kArrayRecorderFn, &kFlatten})
        if (!HashOk(img, *r)) return false;
    return LiteralsOk(img, kStateSortBytes, std::size(kStateSortBytes)) && Address(img, "env.flat") &&
           Address(img, "env.flat_count") && Address(img, "st.mt") && Address(img, "st.gpu_cull");
}

bool GeometryStatsBytesOk(const opws::ImageInfo& img) {
    return img.timeDateStamp == kBuildTimestamp && HashOk(img, kNodeThunks);
}

bool VendorCheckOk(const opws::ImageInfo& img) {
    if (img.timeDateStamp != kBuildTimestamp || !Address(img, "gpu.vendor") ||
        !CallMatches(img, kVendorCheckCall.site, kVendorCheckCall.callee))
        return false;
    const uint32_t lo = static_cast<uint32_t>(img.code.begin - img.base);
    const uint32_t at = kVendorCheckCall.callee;
    return at >= lo && at + sizeof(kVendorCheckBody) <= lo + img.code.size &&
           std::memcmp(img.base + at, kVendorCheckBody, sizeof(kVendorCheckBody)) == 0;
}

bool PostConsumersOk(const opws::ImageInfo& img) {
    if (img.timeDateStamp != kBuildTimestamp) return false;
    for (const auto& r : kPostConsumers)
        if (!HashOk(img, r)) return false;
    return true;
}

const std::vector<Data>& AllData() {
    using T = Type;
    static const std::vector<Data> data = {
        // Upscaler in-place output (0.10.0): the post-chain argument history + idx * 0x60
        {"post.history_idx", 0xA683D8, 0x1AFCF4, 7, T::U8},  // movzx eax,byte [idx]
        {"post.history", 0xA68318, 0x1AFD03, 7, T::Ptr},     // lea rax,[history objects]
        // experiments (written)
        {"shadow.distance", 0xA67D50, 0x1AD9D1, 8, T::F32},     // movss xmm3,[dist] (its only reader)
        {"shadow.cascades", 0xA67D4C, 0x1AD968, 7, T::U32},     // movsxd rbx,[count]
        {"shadow.distance_copy", 0xA67D54, 0x1AD9D9, 8, T::F32},  // movss [copy],xmm3 (read by the CB fill and fog)
        {"lod.instance_buffer", 0xA66780, 0x1C0F24, 7, T::Ptr},    // lea rcx,[buffer object]
        {"d3d.context", 0x77D058, 0x44F6E6, 7, T::Ptr},            // mov rcx,[ID3D11DeviceContext*] (GetData)
        // GPU queue (0.10.0): the engine's GPU-timer ring, FUN_140456560 (Present task)
        {"gq.ring_w", 0x77D02C, 0x4567F9, 6, T::U32},          // mov [W],eax (W = (W + 1) & 15, before Present)
        {"gq.ring_r", 0x77D030, 0x4569C9, 6, T::U32},          // mov [R],eax (R = (R + 1) & 15, after a read)
        {"gq.ring_slots", 0x77D200, 0x45677C, 7, T::Ptr},      // lea rdi,[slots] (16 x 0x30 bytes)
        {"gq.ring_disjoint", 0x77D210, 0x456831, 7, T::Ptr},   // lea rbx,[slots + 0x10] (the readback's base)
        {"d3d.swapchain", 0x77D050, 0x4567EB, 7, T::Ptr},      // mov rcx,[IDXGISwapChain*] (Present)
        {"lod.instance_capacity", 0xA667A8, 0x1C0E08, 6, T::U32},  // mov eax,[capacity in bytes]
        {"shadow.split_table", 0x682C60, 0x1BC926, 7, T::F32},  // lea rax,[table] (FUN_1401BC870, its only reader)
        {"scene.graph", 0xA65390, 0x1AD344, 8, T::Ptr},         // cmp qword [scene graph],0
        {"ssr.enabled", 0xA67121, 0x1AF3C2, 7, T::U8},
        {"ssr.reset", 0xA67122, 0x1B1700, 7, T::U8},
        {"ao.enabled", 0xA66DC1, 0x1AF2F6, 7, T::U8},
        {"ao.history_valid", 0xA66DC5, 0x1B16CA, 7, T::U8},
        {"dof.enabled", 0xA66BC8, 0x1AFC20, 7, T::U8},
        {"dof.rebuild", 0xA66BC9, 0x1B16AC, 7, T::U8},
        {"ocean.levels", 0xA65414, 0x1D5567, 7, T::U32},  // never written by the engine: 0 = by camera height
        // counters (read after the scene)
        {"cnt.opaque_indices", 0xA66450, 0x1BED66, 7, T::U64},  // pre-cull index sum of buckets 5-9
        {"cnt.prepass", 0xA66058, 0x1BEAD9, 6, T::U32},         // bucket 4 = depth-prepass items
        {"cnt.b5", 0xA660A8, 0x1B0B1E, 7, T::U32},              // environment / props
        {"cnt.b6", 0xA660F8, 0x1B0DD6, 6, T::U32},
        {"cnt.b7", 0xA66148, 0x1B0BC1, 7, T::U32},              // cel characters
        {"cnt.b8", 0xA66198, 0x1B0E86, 6, T::U32},
        {"cnt.b9", 0xA661E8, 0x1AF076, 7, T::U32},
        {"cnt.csm0", 0xA65F18, 0x1BEC38, 6, T::U32},            // shadow casters per cascade (stride 0x50)
        {"cnt.csm_items0", 0xA66570, 0x1BEC45, 6, T::U32},      // flattened per cascade (stride 0x10)
        {"cnt.decals", 0xA66440, 0x1BED58, 7, T::U32},          // buckets 10-13 (0 when the decal pass did not run)
        {"cnt.local_lights", 0xA6B170, 0x1AE538, 7, T::U32},    // shadowed local lights
        // state (logged)
        {"st.shadow_quality", 0xA67C78, 0x1AD04C, 6, T::U32},
        {"st.shadow_width", 0xA67CB0, 0x1ADA87, 6, T::U32},
        {"st.ssr_level", 0xA66EF8, 0x1AD09B, 6, T::U32},
        {"st.ssr_env", 0xA65404, 0x1AF39E, 7, T::U8},
        {"st.fog_level", 0xA67140, 0x1DB736, 7, T::U32},
        {"st.fog_enabled", 0xA67208, 0x1B163C, 6, T::U8},
        {"st.ao_level", 0xA66BD8, 0x1AD078, 6, T::U32},
        {"st.clouds", 0xA68940, 0x1B176A, 6, T::U8},
        {"st.mask", 0xA68942, 0x1AED92, 7, T::U8},
        {"st.ocean", 0xA68E3C, 0x1AF07F, 7, T::U8},
        {"st.sun", 0x77DD38, 0x1AAA52, 8, T::F32},
        {"st.special", 0xA65382, 0x1AD608, 7, T::U8},
        {"st.lighting_block", 0xA653E8, 0x1AF37D, 7, T::U8},
        // 0.11.0 environment pass (FUN_1401B06B0 and its recorders)
        {"cull.enabled", 0xA665E1, 0x1C24DA, 7, T::U8},     // cmp [an occlusion cull ran this scene],r8b
        {"cull.args", 0xA665E8, 0x1C24ED, 7, T::Ptr},       // lea rax,[args objects] (stride 0x38)
        {"cull.args_idx", 0xA66690, 0x1C24E3, 6, T::U32},   // mov eax,[current args object]
        {"env.flat", 0xA66558, 0x1C24FC, 7, T::Ptr},        // mov rax,[flat b5 node array] (its only reader)
        {"env.flat_count", 0xA66560, 0x1B0729, 7, T::U32},  // cmp dword [count],0x64
        {"st.gpu_cull", 0xA653EC, 0x1B0188, 7, T::U8},      // cmp byte [GPU-cull recorders],0
        {"st.mt", 0xA653C5, 0x1B06ED, 7, T::U8},            // movzx ebx,byte [multi-thread recording]
        {"st.alt_ib", 0xA665E3, 0x1C2297, 7, T::U8},        // movzx eax,byte [prepass alternate IB]
        {"gpu.vendor", 0x77D098, 0x456550, 10, T::U32},     // cmp dword [DXGI VendorId],0x1002 (its only reader)
    };
    return data;
}

const Data* FindData(const char* name) {
    for (const auto& d : AllData())
        if (std::strcmp(d.name, name) == 0) return &d;
    return nullptr;
}

bool CallMatches(const opws::ImageInfo& img, uint32_t site, uint32_t callee) {
    if (!img.code.begin || site < img.code.begin - img.base ||
        site + 5 > static_cast<uint32_t>(img.code.begin - img.base + img.code.size))
        return false;
    const uint8_t* p = img.base + site;
    int32_t disp;
    std::memcpy(&disp, p + 1, 4);
    return p[0] == 0xE8 && static_cast<int64_t>(site) + 5 + disp == static_cast<int64_t>(callee);
}

bool DataMatches(const opws::ImageInfo& img, const Data& d) {
    if (!img.code.begin || d.insnLen < 5 || d.insn < img.code.begin - img.base ||
        d.insn + d.insnLen > static_cast<uint32_t>(img.code.begin - img.base + img.code.size))
        return false;
    const uint8_t* p = img.base + d.insn;
    for (int k = 1; k + 4 <= d.insnLen; ++k) {
        int32_t disp;
        std::memcpy(&disp, p + k, 4);
        if (static_cast<int64_t>(d.insn) + d.insnLen + disp == static_cast<int64_t>(d.rva)) return true;
    }
    return false;
}

uint8_t* Address(const opws::ImageInfo& img, const char* name) {
    const Data* d = FindData(name);
    return d && img.timeDateStamp == kBuildTimestamp && DataMatches(img, *d) ? img.base + d->rva : nullptr;
}

}  // namespace opwsu::pinned
