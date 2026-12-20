#include "hud.h"

#include <d3d11.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

#include "log.h"
#include "opws_hud_api.h"
#include "version.h"

namespace opwsu::hud {

namespace {

constexpr int kTextureStep = 64;  // texture sizes grow in steps of this many pixels

Config g_cfg;
Refs g_refs;
HMODULE g_self = nullptr;
OwnStateFn g_ownState = nullptr;
bool g_on = false;  // render thread (Init sets it before the game's threads run)
std::atomic<bool> g_sceneSeen{false};
PanelVisibility g_visibility{0};
int64_t g_lastUs = 0;

// Toasts: Notify may come from any toggle site; the HUD frame takes the pending one.
SRWLOCK g_toastLock = SRWLOCK_INIT;
ToastModel g_pending;
bool g_hasPending = false;
ToastModel g_toast;         // render thread: the toast shown until g_toastUntilUs
int64_t g_toastUntilUs = 0;

// OPWSFix's export (render thread).
enum class FixLink { Unknown, Absent, Ready, Off };
FixLink g_fix = FixLink::Unknown;
OpwsGetHudStateFn g_fixFn = nullptr;
OpwsHudState g_fixState{};
bool g_fixHave = false;        // g_fixState holds a good read
bool g_fixLogged = false;
bool g_fixBaseline = false;    // the change counters below are from the previous frame's read
uint32_t g_fixCount = 0;
uint32_t g_fixSeq[kOpwsHudMaxEntries] = {};
char g_fixKeysChecked[kOpwsHudMaxEntries][sizeof(OpwsHudEntry::key)] = {};
bool g_fixKeysValid = false;
std::vector<std::string> g_clashesLogged;

// One drawn box: its pixels, what they show, and the texture they were uploaded into.
struct Layer {
    Image img;
    int scale = 0;
    bool bgra = false;
    bool rastered = false;
    bool upload = false;  // img changed since the last upload
    ID3D11Texture2D* tex = nullptr;
    int capW = 0, capH = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
};
Layer g_panel, g_toastLayer;
PanelModel g_panelShown;
ToastModel g_toastShown;
ID3D11Device* g_texDevice = nullptr;  // the device the layers' textures belong to (not referenced)
bool g_loggedDesc = false, g_loggedGetBuffer = false;

bool HudFormat(DXGI_FORMAT f, bool* bgra) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: *bgra = false; return true;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: *bgra = true; return true;
        default: return false;
    }
}

// ---------------- D3D calls, each SEH-guarded (the swap chain and the device come from engine memory) ----------------

void ReleaseSeh(IUnknown* u) {
    if (!u) return;
    __try {
        u->Release();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

struct AcquireCall {
    IDXGISwapChain* swapChain;
    ID3D11DeviceContext* context;
    ID3D11Texture2D* backBuffer;  // referenced: released by DrawSeh (or by the caller when nothing is drawn)
    ID3D11Device* device;         // the immediate context's device (not referenced)
    D3D11_TEXTURE2D_DESC desc;
    HRESULT hr;
    bool sameDevice;
    DWORD fault;
};

// The back buffer, its description and whether it belongs to the device of the context that copies into it.
void AcquireSeh(AcquireCall* c) {
    __try {
        c->hr = c->swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&c->backBuffer));
        if (FAILED(c->hr) || !c->backBuffer) return;
        c->backBuffer->GetDesc(&c->desc);
        ID3D11Device *bbDev = nullptr, *ctxDev = nullptr;
        c->backBuffer->GetDevice(&bbDev);
        c->context->GetDevice(&ctxDev);
        c->sameDevice = bbDev && bbDev == ctxDev;
        c->device = ctxDev;
        if (bbDev) bbDev->Release();
        if (ctxDev) ctxDev->Release();  // the context keeps its device alive
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        c->fault = GetExceptionCode();
    }
}

struct LayerCall {
    const uint32_t* px;
    int w, h;
    bool upload;
    ID3D11Texture2D* tex;  // in/out
    int capW, capH;        // in/out
    DXGI_FORMAT fmt;       // in/out: the texture's
    CopyBox box;
};

struct DrawCall {
    ID3D11Device* device;
    ID3D11DeviceContext* context;
    ID3D11Texture2D* backBuffer;
    DXGI_FORMAT format;
    LayerCall* layers[2];
    int count;
    HRESULT createHr;
    DWORD fault;
};

int RoundUp(int v) { return (v + kTextureStep - 1) / kTextureStep * kTextureStep; }

// Uploads the layers whose pixels changed (a texture is recreated only to grow or for another format), copies them
// into the back buffer and releases the back buffer: its reference never outlives this call.
void DrawSeh(DrawCall* c) {
    __try {
        for (int i = 0; i < c->count; ++i) {
            LayerCall* l = c->layers[i];
            if (l->upload) {
                if (!l->tex || l->capW < l->w || l->capH < l->h || l->fmt != c->format) {
                    if (l->tex) l->tex->Release();
                    l->tex = nullptr;
                    D3D11_TEXTURE2D_DESC d{};
                    d.Width = static_cast<UINT>(RoundUp(l->w));
                    d.Height = static_cast<UINT>(RoundUp(l->h));
                    d.MipLevels = 1;
                    d.ArraySize = 1;
                    d.Format = c->format;
                    d.SampleDesc.Count = 1;
                    d.Usage = D3D11_USAGE_DEFAULT;
                    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    const HRESULT hr = c->device->CreateTexture2D(&d, nullptr, &l->tex);
                    if (FAILED(hr) || !l->tex) {
                        c->createHr = FAILED(hr) ? hr : E_POINTER;
                        l->tex = nullptr;
                        break;
                    }
                    l->capW = static_cast<int>(d.Width), l->capH = static_cast<int>(d.Height), l->fmt = c->format;
                }
                const D3D11_BOX all{0, 0, 0, static_cast<UINT>(l->w), static_cast<UINT>(l->h), 1};
                c->context->UpdateSubresource(l->tex, 0, &all, l->px, static_cast<UINT>(l->w) * 4, 0);
                l->upload = false;
            }
            const CopyBox& b = l->box;
            if (b.w <= 0 || b.h <= 0 || !l->tex) continue;
            const D3D11_BOX src{static_cast<UINT>(b.srcX), static_cast<UINT>(b.srcY), 0,
                                static_cast<UINT>(b.srcX + b.w), static_cast<UINT>(b.srcY + b.h), 1};
            c->context->CopySubresourceRegion(c->backBuffer, 0, static_cast<UINT>(b.dstX), static_cast<UINT>(b.dstY), 0,
                                              l->tex, 0, &src);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        c->fault = GetExceptionCode();
    }
    ReleaseSeh(c->backBuffer);
    c->backBuffer = nullptr;
}

struct FixCall {
    OpwsGetHudStateFn fn;
    OpwsHudState* out;
    int result;
    DWORD fault;
};

void FixSeh(FixCall* c) {
    __try {
        c->result = c->fn(c->out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        c->fault = GetExceptionCode();
    }
}

// ---------------- state ----------------

void ReleaseTextures() {
    for (Layer* l : {&g_panel, &g_toastLayer}) {
        ReleaseSeh(l->tex);
        l->tex = nullptr;
        l->capW = l->capH = 0;
        l->fmt = DXGI_FORMAT_UNKNOWN;
        l->upload = l->rastered;  // a new texture needs the pixels again
    }
}

void Disable(const char* why) {
    OPWS_LOG("HUD: %s - HUD off for this session", why);
    g_on = false;
    ReleaseTextures();
}

void ShowToast(const ToastModel& t, int64_t nowUs, float seconds) {
    g_toast = t;
    g_toastUntilUs = nowUs + static_cast<int64_t>(static_cast<double>(seconds) * 1e6);
}

const char* FixStateText(const OpwsHudEntry& e) {
    switch (e.state) {
        case kOpwsHudOn: return "ON";
        case kOpwsHudOff: return "OFF";
        case kOpwsHudValue: return e.value[0] ? e.value : "?";
        default: return nullptr;  // hidden (or a state this version does not know)
    }
}

// Finds OPWSFix's export: OPWSFix.asi by name, else any loaded module exporting it (another file name).
void LinkOpwsFix() {
    g_fix = FixLink::Absent;
    const HMODULE byName = GetModuleHandleW(L"OPWSFix.asi");
    HMODULE found = byName;
    FARPROC fn = found ? GetProcAddress(found, OPWS_HUD_EXPORT_NAME) : nullptr;
    if (!fn) {
        std::vector<HMODULE> mods(1024);
        DWORD needed = 0;
        if (K32EnumProcessModules(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)),
                                  &needed)) {
            mods.resize(std::min<size_t>(mods.size(), needed / sizeof(HMODULE)));
            for (HMODULE m : mods) {
                if (m == g_self) continue;
                if ((fn = GetProcAddress(m, OPWS_HUD_EXPORT_NAME)) != nullptr) {
                    found = m;
                    break;
                }
            }
        }
    }
    if (!fn) {
        if (byName)  // an OPWSFix build without the HUD export: not the matching release
            OPWS_LOG("HUD: OPWSFix.asi is loaded but has no %s - its section is not shown; install the OPWSFix "
                     "release that matches this one",
                     OPWS_HUD_EXPORT_NAME);
        else
            OPWS_LOG("HUD: OPWSFix is not loaded (no module exports %s) - its section is not shown",
                     OPWS_HUD_EXPORT_NAME);
        return;
    }
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(found, path, MAX_PATH);
    const wchar_t* name = std::wcsrchr(path, L'\\');
    OPWS_LOG("HUD: OPWSFix's state is read from %ls (HUD API version %u)", name ? name + 1 : path,
             static_cast<unsigned>(kOpwsHudApiVersion));
    g_fixFn = reinterpret_cast<OpwsGetHudStateFn>(reinterpret_cast<void*>(fn));
    g_fix = FixLink::Ready;
}

// One warning per OPWSFix key that is also one of OPWSUpscale's: a press would switch both.
void CheckKeyClashes(const OpwsHudState& s) {
    char keys[kOpwsHudMaxEntries][sizeof(OpwsHudEntry::key)] = {};
    for (uint32_t i = 0; i < s.count; ++i)
        if (s.entries[i].state != kOpwsHudHidden) std::memcpy(keys[i], s.entries[i].key, sizeof(keys[i]));
    if (g_fixKeysValid && std::memcmp(keys, g_fixKeysChecked, sizeof(keys)) == 0) return;
    std::memcpy(g_fixKeysChecked, keys, sizeof(keys));
    g_fixKeysValid = true;
    for (uint32_t i = 0; i < s.count; ++i) {
        if (!keys[i][0]) continue;
        const auto vk = ParseKey(keys[i]);
        if (!vk || !*vk) continue;
        for (const HotkeySlot& slot : HotkeyPriority()) {
            if (g_cfg.*slot.field != *vk) continue;
            std::string id = std::string(s.entries[i].label) + "|" + slot.section + "|" + slot.key;
            if (std::find(g_clashesLogged.begin(), g_clashesLogged.end(), id) != g_clashesLogged.end()) continue;
            g_clashesLogged.push_back(std::move(id));
            OPWS_LOG("WARNING HUD: OPWSFix's \"%s\" key %s is also OPWSUpscale's [%s] %s - one press switches both; "
                     "change one of them (OPWSFix.ini or OPWSUpscale.ini)",
                     s.entries[i].label, KeyName(*vk).c_str(), slot.section, slot.key);
        }
    }
}

// Reads OPWSFix's state (at most once per frame); a changed counter shows a toast, except on the first read.
void ReadOpwsFix(int64_t nowUs, const LiveSettings& live) {
    if (g_fix == FixLink::Unknown) LinkOpwsFix();
    if (g_fix != FixLink::Ready) return;
    OpwsHudState s{};
    s.size = sizeof(s);
    s.version = kOpwsHudApiVersion;
    FixCall call{g_fixFn, &s, 0, 0};
    FixSeh(&call);
    if (call.fault || call.result != 1) {
        if (call.fault)
            OPWS_LOG("HUD: %s raised an exception (%#lx) - OPWSFix's section is off for this session",
                     OPWS_HUD_EXPORT_NAME, call.fault);
        else
            OPWS_LOG("HUD: %s refused HUD API version %u (%u bytes) - OPWSFix's section is off (use the same release "
                     "of both mods)",
                     OPWS_HUD_EXPORT_NAME, static_cast<unsigned>(kOpwsHudApiVersion), static_cast<unsigned>(s.size));
        g_fix = FixLink::Off;
        g_fixHave = g_fixBaseline = false;
        return;
    }
    // strings NUL-terminated whatever was written; never more entries than the array holds
    s.mod[sizeof(s.mod) - 1] = s.modVersion[sizeof(s.modVersion) - 1] = '\0';
    s.count = std::min<uint32_t>(s.count, kOpwsHudMaxEntries);
    for (OpwsHudEntry& e : s.entries) {
        e.label[sizeof(e.label) - 1] = e.key[sizeof(e.key) - 1] = e.value[sizeof(e.value) - 1] = '\0';
    }
    if (!g_fixLogged)
        OPWS_LOG("HUD: %s %s reports %u row(s)", s.mod[0] ? s.mod : "OPWSFix", s.modVersion, s.count);
    g_fixLogged = true;
    CheckKeyClashes(s);
    if (g_fixBaseline && live.hudToasts) {
        for (uint32_t i = 0; i < s.count && i < g_fixCount; ++i) {
            const OpwsHudEntry& e = s.entries[i];
            const char* state = FixStateText(e);
            if (e.changeSeq != g_fixSeq[i] && state) ShowToast({e.label, state, e.key}, nowUs, live.hudToastSec);
        }
    }
    for (uint32_t i = 0; i < s.count; ++i) g_fixSeq[i] = s.entries[i].changeSeq;
    g_fixCount = s.count;
    g_fixBaseline = true;
    g_fixState = s;
    g_fixHave = true;
}

PanelModel BuildPanel() {
    PanelModel m;
    m.title = "OPWS mods";
    if (g_cfg.hudShowKey) m.hint = KeyName(g_cfg.hudShowKey) + ": hide";
    OwnState own;
    if (g_ownState) g_ownState(&own);
    m.sections.push_back({std::string("OPWSUpscale ") + OPWSU_VERSION_STR, std::move(own.entries)});
    if (g_fixHave) {
        Section fix{std::string(g_fixState.mod[0] ? g_fixState.mod : "OPWSFix") + " " + g_fixState.modVersion, {}};
        for (uint32_t i = 0; i < g_fixState.count; ++i) {
            const OpwsHudEntry& e = g_fixState.entries[i];
            if (const char* state = FixStateText(e)) fix.entries.push_back({e.key, e.label, state});
        }
        m.sections.push_back(std::move(fix));
    }
    if (own.optiScalerMenu) m.footer = "Insert: OptiScaler menu";
    return m;
}

// Rasterizes a layer again when what it shows, the scale or the channel order changed.
template <typename Model>
void Refresh(Layer& l, const Model& model, Model& shown, Layout (*layout)(const Model&), int scale, bool bgra) {
    if (l.rastered && model == shown && l.scale == scale && l.bgra == bgra) return;
    Rasterize(layout(model), scale, bgra, &l.img);
    shown = model;
    l.scale = scale, l.bgra = bgra;
    l.rastered = l.upload = true;
}

LayerCall CallFor(Layer& l, const CopyBox& box) {
    return {l.img.px.data(), l.img.w, l.img.h, l.upload, l.tex, l.capW, l.capH, l.fmt, box};
}

void TakeBack(Layer& l, const LayerCall& c) {
    l.upload = c.upload;
    l.tex = c.tex;
    l.capW = c.capW, l.capH = c.capH;
    l.fmt = c.fmt;
}

void Draw(bool panel, bool toast, const LiveSettings& live) {
    auto* const sc = g_refs.swapChain ? static_cast<IDXGISwapChain*>(*g_refs.swapChain) : nullptr;
    ID3D11DeviceContext* const ctx = *g_refs.context;
    if (!sc || !ctx || !*g_refs.device) return;  // not created yet
    AcquireCall a{};
    a.swapChain = sc;
    a.context = ctx;
    AcquireSeh(&a);
    if (a.fault) {
        ReleaseSeh(a.backBuffer);
        char why[96];
        std::snprintf(why, sizeof(why), "reading the back buffer raised an exception (%#lx)", a.fault);
        Disable(why);
        return;
    }
    if (FAILED(a.hr) || !a.backBuffer) {
        if (!g_loggedGetBuffer)
            OPWS_LOG("HUD: IDXGISwapChain::GetBuffer failed (%#lx) - frame not drawn (logged once)",
                     static_cast<unsigned long>(a.hr));
        g_loggedGetBuffer = true;
        return;
    }
    const D3D11_TEXTURE2D_DESC& d = a.desc;
    if (!g_loggedDesc)
        OPWS_LOG("HUD: back buffer %ux%u, format %u, %u sample(s), usage %u, bind flags %#x", d.Width, d.Height,
                 static_cast<unsigned>(d.Format), d.SampleDesc.Count, static_cast<unsigned>(d.Usage), d.BindFlags);
    g_loggedDesc = true;
    bool bgra = false;
    const char* bad = d.SampleDesc.Count != 1 ? "the back buffer is multisampled"
                      : !HudFormat(d.Format, &bgra) ? "the back buffer is not an 8-bit RGBA/BGRA format"
                      : !a.sameDevice              ? "the back buffer belongs to another D3D11 device than the game's "
                                                     "immediate context"
                      : d.Width == 0 || d.Height == 0 || d.Width > 16384 || d.Height > 16384
                          ? "unexpected back buffer size"
                          : nullptr;
    if (bad) {
        ReleaseSeh(a.backBuffer);
        Disable(bad);
        return;
    }
    if (a.device != g_texDevice) {  // a new device (the game recreated it): the old textures cannot be used
        ReleaseTextures();
        g_texDevice = a.device;
    }
    const int scale = ResolveScale(live.hudScale, d.Height);
    const int bbW = static_cast<int>(d.Width), bbH = static_cast<int>(d.Height);
    Placement p;
    try {
        if (panel) Refresh(g_panel, BuildPanel(), g_panelShown, &LayoutPanel, scale, bgra);
        if (toast) Refresh(g_toastLayer, g_toast, g_toastShown, &LayoutToast, scale, bgra);
        const auto corner = static_cast<Corner>(std::clamp(live.hudPosition, 0, 3));
        p = Place(corner, bbW, bbH, scale, panel ? g_panel.img.w : 0, panel ? g_panel.img.h : 0,
                  toast ? g_toastLayer.img.w : 0, toast ? g_toastLayer.img.h : 0);
    } catch (...) {  // out of memory
        ReleaseSeh(a.backBuffer);
        Disable("cannot build the HUD image (out of memory)");
        return;
    }
    LayerCall panelCall = CallFor(g_panel, ClipToBackBuffer(p.panel, bbW, bbH));
    LayerCall toastCall = CallFor(g_toastLayer, ClipToBackBuffer(p.toast, bbW, bbH));
    DrawCall c{};
    c.device = a.device;
    c.context = ctx;
    c.backBuffer = a.backBuffer;
    c.format = d.Format;
    if (panel) c.layers[c.count++] = &panelCall;
    if (toast) c.layers[c.count++] = &toastCall;
    DrawSeh(&c);
    TakeBack(g_panel, panelCall);
    TakeBack(g_toastLayer, toastCall);
    if (c.fault || FAILED(c.createHr)) {
        char why[96];
        if (c.fault)
            std::snprintf(why, sizeof(why), "a D3D11 call raised an exception (%#lx)", c.fault);
        else
            std::snprintf(why, sizeof(why), "cannot create its texture (%#lx)", static_cast<unsigned long>(c.createHr));
        Disable(why);
    }
}

}  // namespace

void Init(const Config& cfg, const Refs& refs, HMODULE self, OwnStateFn ownState) {
    g_cfg = cfg;
    g_refs = refs;
    g_self = self;
    g_ownState = ownState;
    g_visibility = PanelVisibility(static_cast<int64_t>(cfg.hudStartupSec) * 1'000'000);
    if (!cfg.hudEnabled) {
        OPWS_LOG("HUD: off ([HUD] Enabled=0)");
        return;
    }
    if (!refs.device || !refs.context || !refs.swapChain) {
        OPWS_LOG("HUD: the game's swap chain or D3D11 device was not found (not the supported game build?) - off");
        return;
    }
    g_on = true;
    const LiveSettings& l = cfg.live;
    char startup[64] = "no startup panel";
    if (cfg.hudStartupSec > 0)
        std::snprintf(startup, sizeof(startup), "startup panel %d s after the first 3D scene", cfg.hudStartupSec);
    char scale[16] = "auto";
    if (l.hudScale > 0) std::snprintf(scale, sizeof(scale), "%d", l.hudScale);
    char toasts[24] = "off";
    if (l.hudToasts) std::snprintf(toasts, sizeof(toasts), "%.1f s", l.hudToastSec);
    OPWS_LOG("HUD: on | show key %s, %s (focused time), position %s, scale %s, toasts %s", KeyName(cfg.hudShowKey).c_str(),
             startup, CornerName(static_cast<Corner>(std::clamp(l.hudPosition, 0, 3))), scale, toasts);
}

bool Enabled() { return g_on; }

void SceneRendered() {
    if (!g_sceneSeen.load(std::memory_order_relaxed)) g_sceneSeen.store(true, std::memory_order_relaxed);
}

void Notify(std::string_view label, std::string_view state, std::string_view key) {
    if (!g_on) return;
    AcquireSRWLockExclusive(&g_toastLock);
    g_pending = {std::string(label), std::string(state), std::string(key)};
    g_hasPending = true;
    ReleaseSRWLockExclusive(&g_toastLock);
}

void OnFrame(const FrameInput& in) {
    if (!g_on || !in.live) return;
    const LiveSettings& live = *in.live;
    const int64_t frameUs = g_lastUs ? in.nowUs - g_lastUs : 0;
    g_lastUs = in.nowUs;
    if (g_sceneSeen.load(std::memory_order_relaxed)) g_visibility.SceneRendered();
    if (in.showPressed) g_visibility.ShowKeyPressed();
    const bool focus = g_visibility.Counting() && in.hasFocus && in.hasFocus();
    const bool panel = g_visibility.Update(frameUs, focus);

    ToastModel pending;
    bool hasPending = false;
    AcquireSRWLockExclusive(&g_toastLock);
    if (g_hasPending) {
        pending = std::move(g_pending);
        hasPending = true;
        g_hasPending = false;
    }
    ReleaseSRWLockExclusive(&g_toastLock);
    if (hasPending && live.hudToasts) ShowToast(pending, in.nowUs, live.hudToastSec);

    // OPWSFix: read when the panel shows it or a toast may come from it; otherwise the next read starts afresh
    if (panel || live.hudToasts)
        ReadOpwsFix(in.nowUs, live);
    else
        g_fixBaseline = false;

    const bool toast = live.hudToasts && in.nowUs < g_toastUntilUs;
    if (!panel && !toast) return;
    Draw(panel, toast, live);
}

}  // namespace opwsu::hud
