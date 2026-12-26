#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace opwsu {

// Settings re-read from the ini while the game runs (1-2 s after it was saved; edits apply without a restart).
struct LiveSettings {
    bool skipGameTaa = true;        // [Upscaler] SkipGameTaa: the game's TAA draw is skipped on upscaler frames
    bool outlineFix = true;         // [Upscaler] OutlineFix: outline width as at the output resolution in upscaling
                                    // modes
    float outlineThinning = 0.25f;  // [Upscaler] OutlineThinning 0..0.6: extra thinning per unit of (1/scale - 1)
    bool upscalerInPlace = true;    // [Upscaler] InPlaceOutput: the post chain reads the upscaler's output itself (no
                                    // per-frame copy over the TAA's output) on frames whose TAA draw is skipped
    bool mipBias = true;            // [Upscaler] MipBias: negative texture LOD bias for the scene in upscaling modes
    float mipBiasOffset = 0.f;      // [Upscaler] MipBiasOffset -2..4: added to log2(scale) (0 = native detail; a
                                    // positive value blurs the scene textures on purpose: a visible check)
    // [Experiments] (Phase 6a): measurement A/B switches, each off (= the game's own value) by default.
    float shadowDistance = 0.f;     // ShadowDistance 0 or 50..200 m: sun shadow range (game 200); the volumetric
                                    // fog keeps the game's range
    float shadowLastSplit = 0.f;    // ShadowLastSplit 0 or 0.3..0.95: far end of the last cascade (where sun shadows
                                    // stop) as a fraction of the range (game 0.65); smaller = fewer casters
    float smallObjectCull = 0.f;    // SmallObjectCull 0 or 1..64: objects smaller than this many pixels/texels on
                                    // screen and in the shadow maps are not drawn (game 10)
    bool ssr = true;                // SSR 0: screen-space reflections off
    bool ao = true;                 // AO 0: ambient occlusion off
    bool dof = true;                // DoF 0: depth of field off
    int oceanLevels = 0;            // OceanLevels 0 or 4..12: ocean mesh rings (game: by camera height, up to ~12)
    float lodScale = 0.f;           // LodScale 0 or 0.5..2: LOD distances x this (> 1 = coarser LODs sooner; it also
                                    // brings the objects' own draw-distance cut closer) - measurement
    // 0.11.0 environment-pass experiments (G-buffer environment, call 0x1AEF2C -> FUN_1401B06B0)
    bool directDraw = false;        // DirectDraw: environment (b5) and character (b7) items draw with DrawIndexed
                                    // instead of the occlusion-culled DrawIndexedInstancedIndirect
    bool fullPrepass = false;       // FullPrepass: the depth prepass takes the non-AMD path (far items drawn too)
    bool stateSort = false;         // StateSort: the flat b5 array sorted by state inside each technique run
    bool pipelineStats = false;     // [Diagnostics] PipelineStats: primitives/pixels per segment (small GPU cost)
    bool geometryStats = false;     // [Diagnostics] GeometryStats (0.11.0): environment-pass census and command
                                    // histogram, sampled 1 scene in 8, logged with the perf block
    // [CPU] (Phase 7b): CPU savings, on by default (the ToggleKey compares with the game's own waits)
    bool quietGpuWait = true;       // QuietGpuWait: the render thread sleeps through the GPU-timer wait
    bool assetYieldSleep = true;    // AssetYieldSleep: the Asset Manager sleeps in long SwitchToThread streaks
    // [GpuQueue] (0.10.0): the GPU no longer idles between frames (the ToggleKey compares with the game's pacing)
    int gqMode = 1;                 // Mode 0 = the game's pacing, 1 = early release (next list handed over once the
                                    // GPU reaches the release marker), 2 = no wait (queue bounded by MaxFrameLatency)
    int gqMaxFrameLatency = 1;      // MaxFrameLatency 1..3 (mode 2 only): IDXGIDevice1::SetMaximumFrameLatency
    int gqReleaseAt = 0;            // ReleaseAt 0 = marker after the TAA/upscaler, 1 = before the TAA/upscaler
    float gqMaxRunwayMs = 1.f;      // MaxRunwayMs 0.1..10: release at the marker only while the GPU work after it
                                    // (measured, worst recent frame) is at most this; else wait for the list end
    // [HUD] (1.0.0): how the on-screen panel and the toasts look
    int hudPosition = 0;            // Position: hud::Corner (TopLeft, TopRight, BottomLeft, BottomRight)
    int hudScale = 0;               // Scale 0..4: 0 = from the back buffer height, else font pixels per unit
    bool hudToasts = true;          // Toasts: a short message when a hotkey changes something
    float hudToastSec = 2.5f;       // ToastSeconds 0.5..10
    bool operator==(const LiveSettings&) const = default;
};

struct Config {
    // [Diagnostics] (Phase 6a.1): experiment A/B and quick visual comparison of the [Experiments] switches
    uint32_t expAbKey = 0;      // ExperimentABKey: automatic A/B of each switch against the game's values (dev tool)
    uint32_t expToggleKey = 0;  // ExperimentToggleKey: all [Experiments] off/on at once (visual comparison, dev tool)
    int expAbWindowSec = 4;
    int expAbCycles = 2;

    // [Diagnostics] (Phase 0)
    bool perfLog = false;       // log FPS, engine GPU/RHI times, scale and per-thread CPU load periodically
    int logIntervalSec = 5;
    uint32_t cpuToggleKey = 0;  // [CPU] ToggleKey: the [CPU] savings off/on, to compare (dev tool)
    uint32_t abKey = 0;         // ABTestKey: starts/stops the scale A/B test (dev tool); 0 = none
    float abScale = 0.5f;       // internal scale used by the B windows
    int abCycles = 3;           // A/B pairs per test
    int abWindowSec = 5;        // length of each A or B window

    // [Validation] (Phase 2)
    uint32_t validateKey = 0;     // ValidateKey (dev tool): read back depth/velocity/color around the TAA and check
                                  // the engine's motion-vector and jitter conventions (0 = no validation; the TAA
                                  // hook stays installed for the upscaler and the GPU queue's release marker)
    int validatePairs = 8;        // pairs of consecutive frames captured per run

    // [Upscaler] (Phase 3: the upscaler OptiScaler runs, as anti-aliasing or upscaling, replacing the TAA's output)
    bool upscalerEnabled = true;        // Enabled: create the upscaler feature (needs OptiScaler); 0 = the mod never
                                        // touches the image
    bool upscalerStartOn = true;        // StartOn: the upscaler shown from the start (the toggle key switches to the
                                        // game's TAA and back)
    uint32_t upscalerToggleKey = 0x79;  // ToggleKey: F10
    float upscalerSharpness = 0.f;      // Sharpness 0..1, handed to the upscaler through NGX
    int upscalerMode = 1;               // Mode: UpscalerMode at start (1 = Quality)
    uint32_t upscalerModeKey = 0x7A;    // ModeKey: F11, cycles the modes
    bool upscalerSaveState = true;      // SaveState: ToggleKey/ModeKey changes written back to StartOn/Mode
    LiveSettings live;

    // [Diagnostics] (Phase 5)
    bool passTimers = false;      // the per-pass GPU report logged with the perf line
    // [Diagnostics] (Phase 6a)
    bool passDetail = false;      // ~35 more timing points inside the passes (shadow cascades, depth prepass, ...)
    bool engineStats = false;     // the engine's own object/draw counters and render state, logged with the perf line
    bool cpuDetail = false;       // CPU vs wall time per segment of the main/render threads, RHI CPU, yield loops
    // [GpuQueue] (0.10.0)
    bool gqMeasure = false;       // Measure: the GPU's idle gap between command lists (log line "GPU gap")
    uint32_t gqToggleKey = 0;     // ToggleKey: the GPU queue off/on (off = the game's pacing), to compare (dev tool)
    // [HUD] (the live part is in LiveSettings)
    bool hudEnabled = true;       // Enabled: 0 = the HUD is never drawn (no cost)
    uint32_t hudShowKey = 0x24;   // ShowKey (Home): shows/hides the on-screen hotkey panel
    int hudStartupSec = 10;       // StartupSeconds 0..120: the panel after the first 3D scene (focused time; 0 = none)
    bool operator==(const Config&) const = default;
};

// ---- ini values ----
// Every value is read the same way: surrounding whitespace is trimmed and anything from a ';' or '#' on is an inline
// comment. A value that cannot be read (or a number out of range) is reported in `warnings` and the default (or the
// nearest bound) is used.

// Hotkeys, case-insensitive: none (or empty) = no key, F1-F24, Home, End, Insert, Delete, PageUp, PageDown, Pause,
// ScrollLock, A-Z, 0-9, Numpad0-Numpad9, or a virtual-key code 0x01-0xFE. nullopt if not recognised.
std::optional<uint32_t> ParseKey(std::string_view text);
// Canonical spelling: "F10", "Home", "PageUp", "A", "5", "Numpad5", "0xNN" for any other code, "none" for 0.
std::string KeyName(uint32_t vk);
// 1/0, true/false, yes/no, on/off (case-insensitive).
std::optional<bool> ParseBool(std::string_view text);
// Whole value only ("5", "-3"); nullopt for anything else ("five", "5x").
std::optional<long long> ParseInt(std::string_view text);
// Whole value only; a decimal comma is accepted ("0,5"). nullopt when not a finite number.
std::optional<float> ParseFloat(std::string_view text);
// Trims the value and cuts an inline ';' or '#' comment.
std::string_view CleanValue(std::string_view raw);

// The ini file in memory: [Section] / Key=Value lines, ';' or '#' comment lines, case-insensitive names, the first of
// a repeated key wins (as the Windows profile API). A UTF-8 BOM is skipped.
class IniText {
public:
    explicit IniText(std::string_view text);
    // nullptr when the key is missing. Marks the key as known (see Unknown()).
    const std::string* Find(std::string_view section, std::string_view key);
    struct Name {
        std::string section, key;  // as written in the file
    };
    // Every key that no Find() asked for (misspelled or obsolete keys), in file order.
    std::vector<Name> UnknownNames() const;
    // The same as "[Section] Key".
    std::vector<std::string> Unknown() const;
    // "[Section] Key" of every Find() that found nothing, in call order.
    const std::vector<std::string>& Absent() const { return absent_; }

private:
    struct Entry {
        std::string section, key, value;
        bool used = false;
    };
    std::vector<Entry> entries_;
    std::vector<std::string> absent_;
};

// Reads the whole file (UTF-8/ANSI, or UTF-16 with a BOM, returned as UTF-8). False when it cannot be opened.
bool ReadIniFile(const std::wstring& path, std::string* text);

// ---- hotkeys ----
// Every hotkey of the mod, in priority order: when two are equal, the later one is unbound at startup. Player keys
// come first, then the developer tools.
struct HotkeySlot {
    const char* section;
    const char* key;
    uint32_t Config::*field;
};
const std::vector<HotkeySlot>& HotkeyPriority();
// Unbinds every key equal to an earlier one of HotkeyPriority(); one warning per unbound key.
void ResolveKeyClashes(Config& c, std::vector<std::string>* warnings);

// ---- loading ----
struct IniReport {
    bool found = false;                 // the file could be read (missing: every value is its default)
    std::vector<std::string> warnings;  // one line per value not used as written, unknown key or unbound key
};
// From text (the live reload reads the file once and parses the copy). Keys this version does not read are reported
// in `warnings`; those of a section or key renamed since an earlier version (the [FSR] section is now [Upscaler], its
// StartWithFsr key is now StartOn) get a warning that names the new name instead. Old names are never read.
Config ParseConfig(std::string_view text, std::vector<std::string>* warnings);
LiveSettings ParseLiveSettings(std::string_view text, std::vector<std::string>* warnings);
// "[Section] Key" of every setting ParseConfig reads that `text` does not contain (tests: the shipped ini is complete).
std::vector<std::string> SettingsMissingFrom(std::string_view text);
Config LoadConfig(const std::wstring& iniPath, IniReport* report = nullptr);

// ---- saving the upscaler state ----
// `text` (an ini) with `key` of [section] set to `value`: every such line keeps its own spelling, spacing before the
// value and inline comment (; or #); a missing key goes after the section's last line, a missing section at the end.
// Line ends follow the text (CRLF when it has any).
std::string SetIniValue(std::string_view text, std::string_view section, std::string_view key, std::string_view value);
// Writes StartOn (and Mode when `mode` is set) to [Upscaler] of the ini at `path`: read, changed in place, written to
// a temporary file that then replaces the ini (never half-written). UTF-16 files are left alone. False + `error`
// when the file cannot be read or written; true when it already held these values.
bool SaveUpscalerState(const std::wstring& path, bool on, const char* mode, std::string* error);

// ---- live reload ----
// Size and last-write time of the ini; exists = false when it cannot be found.
struct FileStamp {
    bool exists = false;
    uint64_t size = 0, writeTime = 0;
    bool operator==(const FileStamp&) const = default;
};
FileStamp StampOf(const std::wstring& path);
// Decides when a changed ini is read again: only once its stamp was the same at two polls in a row (an editor that
// is still writing it is never read half-way) and differs from the one applied last. A missing file is never applied.
class ReloadGate {
public:
    void Reset(const FileStamp& applied) { applied_ = seen_ = applied; }
    bool Poll(const FileStamp& now);

private:
    FileStamp applied_, seen_;
};

}  // namespace opwsu
