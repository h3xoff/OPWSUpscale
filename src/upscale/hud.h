#pragma once
// On-screen HUD (1.0.0): a panel with the hotkeys of OPWSUpscale and OPWSFix and their state, and a toast when a
// hotkey changes something. Copy-only: the text is rasterized on the CPU (hudraster.h) into a texture of the back
// buffer's own format, uploaded only when it changes, and copied into the back buffer with CopySubresourceRegion at
// the pre-Present hook (render thread, immediate context idle). Nothing is bound, so the engine's pipeline state and
// its redundant-state cache are never touched, and the back buffer is released within the same call (the engine's
// ResizeBuffers fails, and the engine then crashes on purpose, while anyone holds a reference to it).
//
// OPWSFix reports its rows through its export OPWSFix_GetHudState (opws_hud_api.h), read at most once per frame.
// Any unexpected back buffer (format, sample count, device) or a fault turns the HUD off with one log line.
#include <windows.h>

#include <cstdint>
#include <string_view>
#include <vector>

#include "config.h"
#include "hudraster.h"

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace opwsu::hud {

struct Refs {
    ID3D11Device* const* device = nullptr;
    ID3D11DeviceContext* const* context = nullptr;
    void* const* swapChain = nullptr;  // the engine's IDXGISwapChain* global (OptiScaler's wrapper when OptiScaler
                                       // is loaded: only IDXGISwapChain methods are called on it)
};

// OPWSUpscale's own part of the panel, filled by the caller (render thread, only while something is drawn).
struct OwnState {
    std::vector<Entry> entries;   // one per bound hotkey whose feature is installed
    bool optiScalerMenu = false;  // OptiScaler is loaded and the upscaler is enabled: the footer names OptiScaler's
                                  // menu key
};
using OwnStateFn = void (*)(OwnState* out);

// Install time, before the game's threads run; logs the HUD configuration once. Off when [HUD] Enabled=0 or a
// reference is missing.
void Init(const Config& cfg, const Refs& refs, HMODULE self, OwnStateFn ownState);
bool Enabled();

// Recording thread, at each scene start: the first one starts the startup panel.
void SceneRendered();

// At a hotkey's toggle site (render thread): the toast "<label>: <state> (<key>)" from the next HUD frame on, when
// [HUD] Toasts=1. A new toast replaces the old one.
void Notify(std::string_view label, std::string_view state, std::string_view key);

struct FrameInput {
    int64_t nowUs = 0;
    bool showPressed = false;        // [HUD] ShowKey pressed this frame (with the game in focus)
    bool (*hasFocus)() = nullptr;    // asked only while the startup panel's time runs
    const LiveSettings* live = nullptr;
};
// Render thread before Present (immediate context idle), before the GPU queue's end-of-frame queries so that they
// cover the HUD's copies. Hidden with no toast: no D3D call.
void OnFrame(const FrameInput& in);

}  // namespace opwsu::hud
