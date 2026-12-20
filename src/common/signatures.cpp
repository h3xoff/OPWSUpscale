#include "signatures.h"

#include <cstring>

#include "pattern.h"

namespace opws {

// All VAs in the notes are for Steam build 4402468 (image base 0x140000000).
const std::vector<SigDef>& AllSignatures() {
    static const std::vector<SigDef> sigs = {
        // ---- frame boundary (Phase 0/1) ----
        {"frame.present_call", "48 8B 0D ?? ?? ?? ?? C6 43 28 01 E8 ?? ?? ?? ?? 8B 05 ?? ?? ?? ?? 44 8B C5",
         SigKind::Code, 11, 0, 0, 0x4567DD,
         "FUN_140456560: call FUN_14044F510 after WaitForSingleObject(frame done) and right before "
         "IDXGISwapChain::Present (call [rax+40h]); the RHI Thread is idle here"},
        {"frame.end_node_lea", "4D 85 C9 74 11 48 8D 0D ?? ?? ?? ??", SigKind::Code, 5, 0, 0, 0x4554D8,
         "FUN_140455460: lea rcx,[FUN_140456540] = fn of the list's last node (SetEvent(frame done)), executed "
         "by the RHI Thread"},

        // ---- dynamic resolution / internal render scale ----
        {"dynres.call", "E8 ?? ?? ?? ?? 48 8D 05 ?? ?? ?? ?? 48 8B F0 48 89 45 B0 83 3D ?? ?? ?? ?? 02",
         SigKind::Code, 0, 0, 0, 0x1AD904, "FUN_1401AD560: call FUN_1401AD410 (dynamic-resolution controller)"},
        {"dynres.enabled", "80 3D ?? ?? ?? ?? 00 75 11 F3 0F 10 05 ?? ?? ?? ?? F3 0F 11 05 ?? ?? ?? ?? C3",
         SigKind::Rip, 0, 2, 7, 0xA65381, "controller entry: cmp byte [dynres enabled],0"},
        {"dynres.scale", "80 3D ?? ?? ?? ?? 00 75 11 F3 0F 10 05 ?? ?? ?? ?? F3 0F 11 05 ?? ?? ?? ?? C3",
         SigKind::Rip, 0, 21, 25, 0xA653A4, "controller: movss [scale],xmm0 (internal render scale, 1.0 = native)"},
        {"dynres.target_fps",
         "80 3D ?? ?? ?? ?? 00 75 11 F3 0F 10 05 ?? ?? ?? ?? F3 0F 11 05 ?? ?? ?? ?? C3 8B 05 ?? ?? ?? ??",
         SigKind::Rip, 0, 28, 32, 0x76C118, "controller: mov eax,[target fps] (int; the frame-rate cap it aims at)"},
        {"rt.full_size", "8B 05 ?? ?? ?? ?? F3 0F 11 0D ?? ?? ?? ?? F3 48 0F 2A C0 F3 0F 59 C1", SigKind::Rip, 0,
         2, 6, 0xA685C4, "FUN_1401CFE10: full render-target width (height follows)"},
        {"rt.render_size", "89 44 24 0C 48 8B 44 24 08 48 89 05 ?? ?? ?? ?? C3", SigKind::Rip, 0, 12, 16, 0xA685D4,
         "FUN_1401CFE10: render size = full size * scale (width, height)"},

        // ---- engine-measured timings ----
        {"gpu.ms_min", "F3 41 0F 10 14 92 F3 0F 11 15 ?? ?? ?? ?? 0F 28 C2 F3 0F 11 15 ?? ?? ?? ?? 41 83 FB 01",
         SigKind::Rip, 0, 10, 14, 0x77D088, "FUN_140456560: min GPU frame ms over the timestamp-query ring"},
        {"gpu.ms_max", "F3 41 0F 10 14 92 F3 0F 11 15 ?? ?? ?? ?? 0F 28 C2 F3 0F 11 15 ?? ?? ?? ?? 41 83 FB 01",
         SigKind::Rip, 0, 21, 25, 0x77D08C, "FUN_140456560: max GPU frame ms over the timestamp-query ring"},
        {"rhi.playback_ms", "F3 0F 10 40 24 8B 05 ?? ?? ?? ?? F3 0F 11 05 ?? ?? ?? ??", SigKind::Rip, 0, 15, 19,
         0x77D094, "FUN_140456560: copy of the RHI Thread's playback ms (rhi+24h) for the frame"},

        // ---- D3D11 globals (D3D11CreateDevice out-params) ----
        {"d3d.context",
         "48 8D 05 ?? ?? ?? ?? 48 89 44 24 48 48 8D 05 ?? ?? ?? ?? 48 89 44 24 40 48 8D 05 ?? ?? ?? ?? 48 89 44 24 38 "
         "C7 44 24 30 07 00 00 00",
         SigKind::Rip, 0, 3, 7, 0x77D058, "D3D11CreateDevice(ppImmediateContext)"},
        {"d3d.device",
         "48 8D 05 ?? ?? ?? ?? 48 89 44 24 48 48 8D 05 ?? ?? ?? ?? 48 89 44 24 40 48 8D 05 ?? ?? ?? ?? 48 89 44 24 38 "
         "C7 44 24 30 07 00 00 00",
         SigKind::Rip, 0, 27, 31, 0x77D048, "D3D11CreateDevice(ppDevice); Flags=0 (not SINGLETHREADED)"},

        // ---- later phases: resolved and validated now so a game update is caught early ----
        {"taa.call", "4C 8B CF 4D 8B C6 49 8B D5 E8 ?? ?? ?? ?? 0F B6 05", SigKind::Code, 9, 0, 0, 0x1AFCEF,
         "Phase 3: call FUN_1401D0D70 (TAA pass recorder)"},
        // ---- Phase 2: inputs of the motion-vector / jitter validation (and of the upscaler later) ----
        {"view.a",
         "48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? F3 0F 10 05 ?? ?? ?? ?? F3 0F 11 44 24 28 48 8D 45 00 48 89 44 24 20 41 "
         "0F 28 DA 4C 8D 05 ?? ?? ?? ?? 48 8B D6 48 8D 0D ?? ?? ?? ??",
         SigKind::Rip, 0, 3, 7, 0xA69360,
         "FUN_1401AD560: lea rcx,[view A] for FUN_1401B46F0 (scene view, jittered projection at +0x68)"},
        {"view.b",
         "48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? F3 0F 10 05 ?? ?? ?? ?? F3 0F 11 44 24 28 48 8D 45 00 48 89 44 24 20 41 "
         "0F 28 DA 4C 8D 05 ?? ?? ?? ?? 48 8B D6 48 8D 0D ?? ?? ?? ??",
         SigKind::Rip, 0, 52, 56, 0xA69610,
         "FUN_1401AD560: lea rcx,[view B] (unjittered view: +0xA8 VP, +0x168 inverse VP, +0x1B8 previous VP)"},
        {"view.b_invvp", "8B 05 ?? ?? ?? ?? 4C 8D 05 ?? ?? ?? ?? 4C 8B 0D ?? ?? ?? ?? 48 8D 0D", SigKind::Rip, 0, 9, 13,
         0xA69778, "sky velocity pass FUN_1401DA860: lea r8,[view B + 0x168] (inverse ViewProj)"},
        {"view.b_camera", "8B 05 ?? ?? ?? ?? 4C 8D 05 ?? ?? ?? ?? 4C 8B 0D ?? ?? ?? ?? 48 8D 0D", SigKind::Rip, 0, 16,
         20, 0xA69890, "sky velocity pass: mov r9,[view B + 0x280] (camera: +0x108 near, +0x10C far, +0x110 reverse-Z)"},
        {"taa.jitter", "48 89 35 ?? ?? ?? ?? 48 89 35 ?? ?? ?? ?? C6 05 ?? ?? ?? ?? 01 66 C7 05 ?? ?? ?? ?? 01 01",
         SigKind::Rip, 0, 3, 7, 0xA685A8,
         "TAA init FUN_1401CF9C0: jitter NDC (x, y), +8 previous, +0x10 phase counter, +0x24 RGBA16F history, +0x26 "
         "jitter enable, +0x28/+0x29 reset flags"},
        {"taa.depth",
         "44 8B 05 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? C6 44 24 30 01 C7 44 24 28 01 00 00 00 C7 44 24 20 01 00 00 00 E8",
         SigKind::Rip, 0, 10, 14, 0xA68FA0,
         "render-target setup: lea rcx,[depth] (engine texture object; +0x10 R32G8X24 texture, DSV D32S8)"},
        {"taa.aa_mode", "83 3D ?? ?? ?? ?? 02 75 ?? 0F B6 0D ?? ?? ?? ?? 8B C1 48 83 F0 01", SigKind::Rip, 0, 2, 7,
         0xA68310, "FUN_1401AD560: cmp [AA mode],2 (the TAA pass runs only in mode 2)"},
        {"taa.half_gate", "80 3D ?? ?? ?? ?? 00 75 18 48 89 54 24 28 48 89 44 24 20", SigKind::Rip, 0, 2, 7, 0xA65352,
         "FUN_1401AD560: cmp byte [..],0 - the TAA call is skipped when it is set"},
        // ---- Phase 3: TAA output (the upscaler result is copied into history[idx] after the TAA pass) ----
        {"taa.history_idx",
         "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 48 89 4C 24 08 57 41 56 41 57 48 83 EC 40 0F B6 05 ?? ?? ?? ?? "
         "4D 8B F9 34 01 4D 8B F0 0F B6 C8 48 8B F2 88 05 ?? ?? ?? ?? 48 8D 05 ?? ?? ?? ??",
         SigKind::Rip, 0, 32, 36, 0xA683D8,
         "TAA FUN_1401D0D70 prologue: movzx eax,[history index] (flipped by the pass; read after it = this frame's output)"},
        {"taa.history",
         "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 48 89 4C 24 08 57 41 56 41 57 48 83 EC 40 0F B6 05 ?? ?? ?? ?? "
         "4D 8B F9 34 01 4D 8B F0 0F B6 C8 48 8B F2 88 05 ?? ?? ?? ?? 48 8D 05 ?? ?? ?? ??",
         SigKind::Rip, 0, 59, 63, 0xA68318,
         "TAA FUN_1401D0D70 prologue: lea rax,[history] (2 engine texture objects, 0x60 apart; RGBA16F, output size)"},
        {"cmd.grow", "48 89 5C 24 08 57 48 83 EC 20 48 8B DA 48 8B F9 E8 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 83 C3 10",
         SigKind::Code, 0, 0, 0, 0x425380, "FUN_140425380: command-buffer chunk growth (recorder wrappers call it)"},
        {"rhi.wait_call", "48 8B 0D ?? ?? ?? ?? 83 CA FF 48 8B 09 FF 15", SigKind::Code, 13, 0, 0, 0x45676F,
         "FUN_140456560: call [WaitForSingleObject] - the render thread waits for the RHI Thread (previous list)"},
        {"rhi.submit_call", "4C 8B 05 ?? ?? ?? ?? 48 8B D0 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? E8", SigKind::Code, 17,
         0, 0, 0x456A0C, "FUN_140456560: call FUN_140455460 (hand the frame's list to the RHI Thread), after Present"},

        {"taa.jitter_mask", "0F 29 B4 24 B0 00 00 00 83 E3 07 0F 29 BC 24 A0 00 00 00", SigKind::Code, 8, 0, 0,
         0x1CFEE4, "Phase 4: and ebx,7 (8 Halton jitter phases)"},
        // ---- Phase 4: post chain at full resolution after upscaling ----
        {"composite.call", "48 8B 0D ?? ?? ?? ?? 48 8D 54 24 20 E8 ?? ?? ?? ?? E8 ?? ?? ?? ?? FF C3 41 3B 5E 48",
         SigKind::Code, 17, 0, 0, 0x51D920,
         "FUN_14051D810: call FUN_1401B0F50 (thunk to the composite FUN_1401D0780: LDR -> main colour target)"},
        {"composite.scale",
         "48 83 EC 38 F3 0F 10 05 ?? ?? ?? ?? F3 0F 10 0D ?? ?? ?? ?? 8B 0D ?? ?? ?? ?? 4C 8B 05 ?? ?? ?? ?? 0F 2F C1 "
         "41 0F 97 C1",
         SigKind::Rip, 0, 16, 20, 0xA685DC,
         "composite FUN_1401D0780: movss xmm1,[scale]; 1.0 > scale selects the bilinear subrect upscale"},
        {"post.ldr", "80 3D ?? ?? ?? ?? 00 74 1E 4C 8B 0D ?? ?? ?? ?? 4C 8D 05 ?? ?? ?? ?? 49 8B D5 48 8B 0D ?? ?? ?? ?? FF 15",
         SigKind::Rip, 0, 12, 16, 0xA65378,
         "FUN_1401AD560 after the tonemap: mov r9,[LDR target] (engine texture object the tonemap writes)"},

        // ---- Phase 5: GPU timing points, CellLine outline, TAA draw gate, material samplers ----
        {"rec.slot", "4C 89 7C 24 20 4C 8B CF 4C 8D 2D ?? ?? ?? ?? 49 8B D5 E8", SigKind::Rip, 0, 11, 15, 0x77D500,
         "FUN_1401AD560: lea r13,[recorder slot] (the frame's main command recorder; TAA rdx, composite rcx)"},
        {"pass.prepass_call", "F3 0F 11 7C 24 28 8B 05 ?? ?? ?? ?? 89 44 24 20 48 8B D6 E8", SigKind::Code, 19, 0, 0,
         0x1ADE5F, "FUN_1401AD560: call FUN_1401C0D40 (last compute prepass before the shadow maps)"},
        {"pass.gbuffer_call", "44 89 64 24 20 4C 8D 0D ?? ?? ?? ?? 48 8B D6 E8", SigKind::Code, 15, 0, 0, 0x1AED8D,
         "FUN_1401AD560: call FUN_1401C1700 (G-buffer setup, after the shadow maps)"},
        {"pass.lighting_call", "4C 8D 0D ?? ?? ?? ?? 48 8B D6 E8 ?? ?? ?? ?? 48 8B D6 E8 ?? ?? ?? ?? 4C 8D 0D", SigKind::Code,
         18, 0, 0, 0x1AF35B, "FUN_1401AD560: call FUN_1401D38F0 (first pass after the G-buffer geometry)"},
        {"pass.post_call", "4D 8B CE 49 8B D5 E8 ?? ?? ?? ?? 80 3D", SigKind::Code, 6, 0, 0, 0x1AFD13,
         "FUN_1401AD560: call FUN_1401DFC20 (exposure, bloom, tonemap)"},
        {"cellline.upload", "41 B9 60 00 00 00 4C 8D 05 ?? ?? ?? ?? 48 8B D6 48 8D 0D ?? ?? ?? ?? E8", SigKind::Code, 23,
         0, 0, 0x1DD175, "CellLine FUN_1401DCF80: call FUN_14044D830(cb, &rec, CellLineParam, 0x60) (constant upload)"},
        {"cellline.dirty", "80 3D ?? ?? ?? ?? 00 75 23 0F B6 42 30 38 05", SigKind::Rip, 0, 2, 7, 0xA68009,
         "CellLine: cmp byte [dirty],0 (nonzero: recompute and upload the constants)"},
        {"taa.draw_tail", "44 8B 05 ?? ?? ?? ?? 33 D2 48 8B 0E E8 ?? ?? ?? ?? 48 8B 0E 33 D2 44 8D 42 05 E8",
         SigKind::Code, 0, 0, 0, 0x1D102D,
         "TAA FUN_1401D0D70 tail: DrawIndexed(count = [global]) via FUN_14044F0D0, then unbind 5 SRVs (FUN_14044EAE0)"},
        {"sampler.bank", "E8 ?? ?? ?? ?? 90 48 8D 1D ?? ?? ?? ?? 48 8B CB E8 ?? ?? ?? ?? 90", SigKind::Rip, 0, 9, 13, 0xA6BAD0,
         "sampler init: lea rbx,[bank]; call FUN_1404876F0 (27 material samplers)"},
        {"sampler.rebuild_jmp", "89 11 44 89 41 04 44 89 49 08 E9", SigKind::Code, 10, 0, 0, 0x4877BA,
         "FUN_1404877B0 (options menu: filter/aniso/bias): jmp FUN_1404876F0 (Releases and recreates the samplers)"},
    };
    return sigs;
}

const SigDef* FindSigDef(const std::string& name) {
    for (const auto& s : AllSignatures())
        if (name == s.name) return &s;
    return nullptr;
}

SigResult Resolve(const ImageInfo& img, const SigDef& def) {
    SigResult r;
    r.def = &def;
    r.base = img.base;
    const auto pat = ParsePattern(def.aob);
    if (!pat) return r;
    const auto hits = Scan(img.code.begin, img.code.size, *pat, 2);
    r.matches = hits.size();
    if (hits.size() != 1) return r;
    auto* m = const_cast<uint8_t*>(hits[0]);
    if (def.kind == SigKind::Code) {
        r.address = m + def.offset;
    } else {
        int32_t disp;
        std::memcpy(&disp, m + def.dispOffset, sizeof(disp));
        r.address = m + def.insnEnd + disp;
    }
    return r;
}

}  // namespace opws
