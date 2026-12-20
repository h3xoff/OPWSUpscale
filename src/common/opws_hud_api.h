// opws_hud_api.h - HUD state exchange between the OPWS mods (ABI version 1).
//
// OPWSUpscale draws the on-screen HUD. OPWSFix has no rendering access, so it
// exports OPWSFix_GetHudState, which OPWSUpscale finds with GetModuleHandle +
// GetProcAddress and calls once per frame on its render thread.
//
// This file is shared: an identical copy lives in OPWSFix and OPWSUpscale
// (src/common/opws_hud_api.h). Keep both copies byte-identical. Any layout
// change must bump kOpwsHudApiVersion.
//
// Rules:
// - Plain data only: no pointers into the other module, no allocation.
// - The caller sets out->size = sizeof(OpwsHudState) and out->version before
//   the call. The callee writes at most out->size bytes and returns 0 if the
//   version is not one it supports.
// - Strings are NUL-terminated ASCII, truncated to fit.
// - changeSeq increases by one each time the entry's state or value changes,
//   so the caller can show a toast on change. It starts at 0.
#pragma once

#include <stdint.h>

#define OPWS_HUD_EXPORT_NAME "OPWSFix_GetHudState"

enum : uint32_t { kOpwsHudApiVersion = 1, kOpwsHudMaxEntries = 8 };

enum OpwsHudEntryState : uint8_t {
    kOpwsHudHidden = 0,  // not shown (feature unavailable or key unbound)
    kOpwsHudOff = 1,     // toggle, currently off
    kOpwsHudOn = 2,      // toggle, currently on
    kOpwsHudValue = 3,   // shows `value` instead of ON/OFF
};

#pragma pack(push, 4)
struct OpwsHudEntry {
    char label[32];      // e.g. "Variable timestep"
    char key[16];        // e.g. "F7"
    char value[24];      // used when state == kOpwsHudValue, e.g. "adaptive"
    uint8_t state;       // OpwsHudEntryState
    uint8_t reserved[3];
    uint32_t changeSeq;
};

struct OpwsHudState {
    uint32_t size;       // set by the caller: sizeof(OpwsHudState)
    uint32_t version;    // set by the caller: kOpwsHudApiVersion
    char mod[16];        // e.g. "OPWSFix"
    char modVersion[16]; // e.g. "1.0.0"
    uint32_t count;      // valid entries in `entries`
    OpwsHudEntry entries[kOpwsHudMaxEntries];
};
#pragma pack(pop)

static_assert(sizeof(OpwsHudEntry) == 80, "OpwsHudEntry layout is part of the ABI");
static_assert(sizeof(OpwsHudState) == 44 + 8 * 80, "OpwsHudState layout is part of the ABI");

// Exported by OPWSFix.asi. Returns 1 on success, 0 on a bad size or version.
typedef int(__cdecl* OpwsGetHudStateFn)(OpwsHudState* out);
