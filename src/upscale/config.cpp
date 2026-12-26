#include "config.h"

#include "upscalerparams.h"
#include "hudraster.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace opwsu {

namespace {

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f'; }

std::string_view Trim(std::string_view s) {
    while (!s.empty() && IsSpace(s.front())) s.remove_prefix(1);
    while (!s.empty() && IsSpace(s.back())) s.remove_suffix(1);
    return s;
}

char Lower(char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

bool EqualNoCase(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return Lower(x) == Lower(y); });
}

// The keys with a name besides F1-F24, A-Z, 0-9 and Numpad0-9.
struct NamedKey {
    const char* name;
    uint32_t vk;
};
constexpr NamedKey kNamedKeys[] = {
    {"Home", 0x24},   {"End", 0x23},      {"Insert", 0x2D}, {"Delete", 0x2E},
    {"PageUp", 0x21}, {"PageDown", 0x22}, {"Pause", 0x13},  {"ScrollLock", 0x91},
};

std::string Format(const char* fmt, ...) {
    char b[400];
    va_list a;
    va_start(a, fmt);
    std::vsnprintf(b, sizeof(b), fmt, a);
    va_end(a);
    return b;
}

std::string Number(double v) { return Format("%g", v); }

// Digits only (no sign, no spaces), base 10 or 16, within lo..hi.
std::optional<uint32_t> Digits(std::string_view d, int base, unsigned long lo, unsigned long hi) {
    if (d.empty() || d.size() > 4) return std::nullopt;
    for (const char c : d)
        if (base == 16 ? !std::isxdigit(static_cast<unsigned char>(c)) : !std::isdigit(static_cast<unsigned char>(c)))
            return std::nullopt;
    const unsigned long n = std::strtoul(std::string(d).c_str(), nullptr, base);
    if (n < lo || n > hi) return std::nullopt;
    return static_cast<uint32_t>(n);
}

// Reads typed values from the ini text; every value not used as written adds one warning.
class Reader {
public:
    Reader(IniText& ini, std::vector<std::string>* warnings) : ini_(ini), warnings_(warnings) {}

    bool Bool(const char* sec, const char* key, bool def) {
        const auto v = Value(sec, key);
        if (!v) return def;
        if (const auto b = ParseBool(*v)) return *b;
        Warn(sec, key, *v, "is not a switch (1/0, true/false, yes/no, on/off)", def ? "1" : "0");
        return def;
    }

    int Int(const char* sec, const char* key, int def, int lo, int hi) {
        const auto v = Value(sec, key);
        if (!v) return def;
        const auto n = ParseInt(*v);
        if (!n) {
            Warn(sec, key, *v, "is not a whole number", std::to_string(def));
            return def;
        }
        const long long c = std::clamp<long long>(*n, lo, hi);
        if (c != *n) Warn(sec, key, *v, Format("is out of range %d..%d", lo, hi).c_str(), std::to_string(c));
        return static_cast<int>(c);
    }

    float Float(const char* sec, const char* key, float def, float lo, float hi) {
        const auto v = Value(sec, key);
        if (!v) return def;
        const auto f = ParseFloat(*v);
        if (!f) {
            Warn(sec, key, *v, "is not a number", Number(def));
            return def;
        }
        const float c = std::clamp(*f, lo, hi);
        if (c != *f) Warn(sec, key, *v, ("is out of range " + Number(lo) + ".." + Number(hi)).c_str(), Number(c));
        return c;
    }

    // [Experiments] values: 0 = the game's value, otherwise lo..hi.
    float Optional(const char* sec, const char* key, float lo, float hi) {
        const auto v = Value(sec, key);
        if (!v) return 0.f;
        const auto f = ParseFloat(*v);
        if (!f) {
            Warn(sec, key, *v, "is not a number", "0 (the game's value)");
            return 0.f;
        }
        if (*f == 0.f) return 0.f;
        const float c = *f < 0.f ? 0.f : std::clamp(*f, lo, hi);
        if (c != *f)
            Warn(sec, key, *v, ("is out of range (0 or " + Number(lo) + ".." + Number(hi) + ")").c_str(),
                 c == 0.f ? "0 (the game's value)" : Number(c));
        return c;
    }

    uint32_t Key(const char* sec, const char* key, uint32_t def) {
        const auto v = Value(sec, key, true);
        if (!v) return def;
        if (const auto k = ParseKey(*v)) return *k;
        Warn(sec, key, *v,
             "is not a key name (none, F1-F24, Home, End, Insert, Delete, PageUp, PageDown, Pause, ScrollLock, A-Z, "
             "0-9, Numpad0-Numpad9 or 0xNN)",
             KeyName(def));
        return def;
    }

    int UpscalerModeValue(const char* sec, const char* key, int def) {
        const auto v = Value(sec, key);
        if (!v) return def;
        const std::wstring w(v->begin(), v->end());  // the mode names are ASCII
        if (const auto m = ParseUpscalerMode(w)) return static_cast<int>(*m);
        Warn(sec, key, *v, "is not a mode (NativeAA, Quality, Balanced, Performance, UltraPerformance)",
             UpscalerModeName(static_cast<UpscalerMode>(def)));
        return def;
    }

    int HudCornerValue(const char* sec, const char* key, int def) {
        const auto v = Value(sec, key);
        if (!v) return def;
        if (const auto c = hud::ParseCorner(*v)) return static_cast<int>(*c);
        Warn(sec, key, *v, "is not a corner (TopLeft, TopRight, BottomLeft, BottomRight)",
             hud::CornerName(static_cast<hud::Corner>(def)));
        return def;
    }

private:
    // The cleaned value; nullopt when the key is missing, or empty (then the default applies without a warning;
    // for a hotkey an empty value is "none").
    std::optional<std::string> Value(const char* sec, const char* key, bool emptyIsValue = false) {
        const std::string* raw = ini_.Find(sec, key);
        if (!raw) return std::nullopt;
        const std::string_view v = CleanValue(*raw);
        if (v.empty() && !emptyIsValue) return std::nullopt;
        return std::string(v);
    }

    void Warn(const char* sec, const char* key, const std::string& value, const char* what, const std::string& used) {
        if (warnings_)
            warnings_->push_back(
                Format("ini: [%s] %s=\"%s\" %s - using %s", sec, key, value.c_str(), what, used.c_str()));
    }

    IniText& ini_;
    std::vector<std::string>* warnings_;
};

LiveSettings ReadLive(Reader& r) {
    LiveSettings l;
    l.skipGameTaa = r.Bool("Upscaler", "SkipGameTaa", l.skipGameTaa);
    l.outlineFix = r.Bool("Upscaler", "OutlineFix", l.outlineFix);
    l.outlineThinning = r.Float("Upscaler", "OutlineThinning", l.outlineThinning, 0.f, 0.6f);
    l.upscalerInPlace = r.Bool("Upscaler", "InPlaceOutput", l.upscalerInPlace);
    l.mipBias = r.Bool("Upscaler", "MipBias", l.mipBias);
    l.mipBiasOffset = r.Float("Upscaler", "MipBiasOffset", l.mipBiasOffset, -2.f, 4.f);
    // 0 = the game's value; anything else is clamped into the range that still renders correctly
    l.shadowDistance = r.Optional("Experiments", "ShadowDistance", 50.f, 200.f);
    l.lodScale = r.Optional("Experiments", "LodScale", 0.5f, 2.f);
    l.shadowLastSplit = r.Optional("Experiments", "ShadowLastSplit", 0.3f, 0.95f);
    l.smallObjectCull = r.Optional("Experiments", "SmallObjectCull", 1.f, 64.f);
    l.ssr = r.Bool("Experiments", "SSR", l.ssr);
    l.ao = r.Bool("Experiments", "AO", l.ao);
    l.dof = r.Bool("Experiments", "DoF", l.dof);
    // at least 4: fewer takes a 16-bit path the game never uses
    l.oceanLevels = static_cast<int>(r.Optional("Experiments", "OceanLevels", 4.f, 12.f));
    l.directDraw = r.Bool("Experiments", "DirectDraw", l.directDraw);
    l.fullPrepass = r.Bool("Experiments", "FullPrepass", l.fullPrepass);
    l.stateSort = r.Bool("Experiments", "StateSort", l.stateSort);
    l.pipelineStats = r.Bool("Diagnostics", "PipelineStats", l.pipelineStats);
    l.geometryStats = r.Bool("Diagnostics", "GeometryStats", l.geometryStats);
    l.quietGpuWait = r.Bool("CPU", "QuietGpuWait", l.quietGpuWait);
    l.assetYieldSleep = r.Bool("CPU", "AssetYieldSleep", l.assetYieldSleep);
    l.gqMode = r.Int("GpuQueue", "Mode", l.gqMode, 0, 2);
    l.gqMaxFrameLatency = r.Int("GpuQueue", "MaxFrameLatency", l.gqMaxFrameLatency, 1, 3);
    l.gqReleaseAt = r.Int("GpuQueue", "ReleaseAt", l.gqReleaseAt, 0, 1);
    l.gqMaxRunwayMs = r.Float("GpuQueue", "MaxRunwayMs", l.gqMaxRunwayMs, 0.1f, 10.f);
    l.hudPosition = r.HudCornerValue("HUD", "Position", l.hudPosition);
    l.hudScale = r.Int("HUD", "Scale", l.hudScale, 0, 4);
    l.hudToasts = r.Bool("HUD", "Toasts", l.hudToasts);
    l.hudToastSec = r.Float("HUD", "ToastSeconds", l.hudToastSec, 0.5f, 10.f);
    return l;
}

}  // namespace

// ---------------- values ----------------

std::string_view CleanValue(std::string_view raw) {
    const size_t c = raw.find_first_of(";#");
    if (c != std::string_view::npos) raw = raw.substr(0, c);
    return Trim(raw);
}

std::optional<uint32_t> ParseKey(std::string_view text) {
    const std::string_view t = CleanValue(text);
    if (t.empty() || EqualNoCase(t, "none")) return 0u;
    for (const NamedKey& k : kNamedKeys)
        if (EqualNoCase(t, k.name)) return k.vk;
    if (t.size() == 1) {
        const char c = static_cast<char>(std::toupper(static_cast<unsigned char>(t[0])));
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return static_cast<uint32_t>(c);  // VK code = ASCII
        return std::nullopt;
    }
    if (t[0] == 'F' || t[0] == 'f') {
        if (const auto n = Digits(t.substr(1), 10, 1, 24)) return 0x70 + *n - 1;  // VK_F1..VK_F24
        return std::nullopt;
    }
    if (t.size() == 7 && EqualNoCase(t.substr(0, 6), "numpad") && t[6] >= '0' && t[6] <= '9')
        return 0x60u + static_cast<uint32_t>(t[6] - '0');  // VK_NUMPAD0..VK_NUMPAD9
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) return Digits(t.substr(2), 16, 0x01, 0xFE);
    return std::nullopt;
}

std::string KeyName(uint32_t vk) {
    if (vk == 0) return "none";
    for (const NamedKey& k : kNamedKeys)
        if (k.vk == vk) return k.name;
    if (vk >= 0x70 && vk <= 0x87) return "F" + std::to_string(vk - 0x70 + 1);
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, static_cast<char>(vk));
    if (vk >= 0x60 && vk <= 0x69) return "Numpad" + std::to_string(vk - 0x60);
    return Format("0x%02X", vk);
}

std::optional<bool> ParseBool(std::string_view text) {
    const std::string_view t = CleanValue(text);
    for (const char* y : {"1", "true", "yes", "on"})
        if (EqualNoCase(t, y)) return true;
    for (const char* n : {"0", "false", "no", "off"})
        if (EqualNoCase(t, n)) return false;
    return std::nullopt;
}

std::optional<long long> ParseInt(std::string_view text) {
    const std::string_view t = CleanValue(text);
    const size_t sign = !t.empty() && (t[0] == '-' || t[0] == '+') ? 1 : 0;
    if (t.size() <= sign || t.size() > 18 ||
        !std::all_of(t.begin() + static_cast<std::ptrdiff_t>(sign), t.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return std::nullopt;
    return std::strtoll(std::string(t).c_str(), nullptr, 10);
}

std::optional<float> ParseFloat(std::string_view text) {
    std::string s(CleanValue(text));
    std::replace(s.begin(), s.end(), ',', '.');  // accept a decimal comma
    if (s.empty() || IsSpace(s[0])) return std::nullopt;
    char* end = nullptr;
    const float v = std::strtof(s.c_str(), &end);
    if (end == s.c_str() || *end != 0 || !std::isfinite(v)) return std::nullopt;
    return v;
}

// ---------------- the file ----------------

IniText::IniText(std::string_view text) {
    if (text.size() >= 3 && text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
    std::string section;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view line = Trim(text.substr(0, nl));
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line[0] == '[') {
            const size_t close = line.find(']');
            if (close != std::string_view::npos) section = std::string(Trim(line.substr(1, close - 1)));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos || section.empty()) continue;
        const std::string_view key = Trim(line.substr(0, eq));
        if (key.empty()) continue;
        const bool repeated = std::any_of(entries_.begin(), entries_.end(), [&](const Entry& e) {
            return EqualNoCase(e.section, section) && EqualNoCase(e.key, key);
        });
        if (!repeated) entries_.push_back({section, std::string(key), std::string(Trim(line.substr(eq + 1)))});
    }
}

const std::string* IniText::Find(std::string_view section, std::string_view key) {
    for (Entry& e : entries_)
        if (EqualNoCase(e.section, section) && EqualNoCase(e.key, key)) {
            e.used = true;
            return &e.value;
        }
    absent_.push_back("[" + std::string(section) + "] " + std::string(key));
    return nullptr;
}

std::vector<IniText::Name> IniText::UnknownNames() const {
    std::vector<Name> r;
    for (const Entry& e : entries_)
        if (!e.used) r.push_back({e.section, e.key});
    return r;
}

std::vector<std::string> IniText::Unknown() const {
    std::vector<std::string> r;
    for (const Name& n : UnknownNames()) r.push_back("[" + n.section + "] " + n.key);
    return r;
}

bool ReadIniFile(const std::wstring& path, std::string* text) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart < (16 << 20);
    std::string raw;
    if (ok && size.QuadPart > 0) {
        raw.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(f, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr) != FALSE;
        raw.resize(got);
    }
    CloseHandle(f);
    if (!ok) return false;
    if (raw.size() >= 2 && static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) {
        // UTF-16 LE (Notepad's "Unicode"): to UTF-8
        std::wstring w((raw.size() - 2) / 2, L'\0');
        std::memcpy(w.data(), raw.data() + 2, w.size() * sizeof(wchar_t));
        const int n = static_cast<int>(w.size());
        const int len = n ? WideCharToMultiByte(CP_UTF8, 0, w.data(), n, nullptr, 0, nullptr, nullptr) : 0;
        std::string u(static_cast<size_t>(std::max(len, 0)), '\0');
        if (len > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), n, u.data(), len, nullptr, nullptr);
        raw = std::move(u);
    }
    *text = std::move(raw);
    return true;
}

// ---------------- hotkeys ----------------

const std::vector<HotkeySlot>& HotkeyPriority() {
    static const std::vector<HotkeySlot> kSlots = {
        {"Upscaler", "ToggleKey", &Config::upscalerToggleKey},
        {"Upscaler", "ModeKey", &Config::upscalerModeKey},
        {"HUD", "ShowKey", &Config::hudShowKey},
        {"GpuQueue", "ToggleKey", &Config::gqToggleKey},
        {"CPU", "ToggleKey", &Config::cpuToggleKey},
        {"Validation", "ValidateKey", &Config::validateKey},
        {"Diagnostics", "ABTestKey", &Config::abKey},
        {"Diagnostics", "ExperimentABKey", &Config::expAbKey},
        {"Diagnostics", "ExperimentToggleKey", &Config::expToggleKey},
    };
    return kSlots;
}

void ResolveKeyClashes(Config& c, std::vector<std::string>* warnings) {
    const auto& slots = HotkeyPriority();
    for (size_t i = 0; i < slots.size(); ++i) {
        uint32_t& k = c.*slots[i].field;
        if (!k) continue;
        for (size_t j = 0; j < i; ++j) {
            if (c.*slots[j].field != k) continue;
            if (warnings)
                warnings->push_back(Format("ini: [%s] %s=%s is already used by [%s] %s - [%s] %s is unbound",
                                           slots[i].section, slots[i].key, KeyName(k).c_str(), slots[j].section,
                                           slots[j].key, slots[i].section, slots[i].key));
            k = 0;
            break;
        }
    }
}

// ---------------- loading ----------------

namespace {
Config ReadConfig(IniText& ini, std::vector<std::string>* warnings) {
    Reader r(ini, warnings);
    Config c;
    c.perfLog = r.Bool("Diagnostics", "PerfLog", c.perfLog);
    c.logIntervalSec = r.Int("Diagnostics", "LogIntervalSec", c.logIntervalSec, 1, 60);
    c.abKey = r.Key("Diagnostics", "ABTestKey", c.abKey);
    c.abScale = r.Float("Diagnostics", "ABTestScale", c.abScale, 0.25f, 0.95f);
    c.abCycles = r.Int("Diagnostics", "ABTestCycles", c.abCycles, 1, 10);
    c.abWindowSec = r.Int("Diagnostics", "ABTestWindowSec", c.abWindowSec, 2, 30);

    c.validateKey = r.Key("Validation", "ValidateKey", c.validateKey);
    c.validatePairs = r.Int("Validation", "ValidatePairs", c.validatePairs, 1, 30);

    c.upscalerEnabled = r.Bool("Upscaler", "Enabled", c.upscalerEnabled);
    c.upscalerStartOn = r.Bool("Upscaler", "StartOn", c.upscalerStartOn);
    c.upscalerToggleKey = r.Key("Upscaler", "ToggleKey", c.upscalerToggleKey);
    c.upscalerSharpness = r.Float("Upscaler", "Sharpness", c.upscalerSharpness, 0.f, 1.f);
    c.upscalerMode = r.UpscalerModeValue("Upscaler", "Mode", c.upscalerMode);
    c.upscalerModeKey = r.Key("Upscaler", "ModeKey", c.upscalerModeKey);
    c.upscalerSaveState = r.Bool("Upscaler", "SaveState", c.upscalerSaveState);
    c.live = ReadLive(r);
    c.passTimers = r.Bool("Diagnostics", "PassTimers", c.passTimers);
    c.passDetail = r.Bool("Diagnostics", "PassDetail", c.passDetail);
    c.engineStats = r.Bool("Diagnostics", "EngineStats", c.engineStats);
    c.cpuDetail = r.Bool("Diagnostics", "CpuDetail", c.cpuDetail);
    c.expAbKey = r.Key("Diagnostics", "ExperimentABKey", c.expAbKey);
    c.expToggleKey = r.Key("Diagnostics", "ExperimentToggleKey", c.expToggleKey);
    c.cpuToggleKey = r.Key("CPU", "ToggleKey", c.cpuToggleKey);
    c.expAbWindowSec = r.Int("Diagnostics", "ExperimentABWindowSec", c.expAbWindowSec, 3, 10);
    c.expAbCycles = r.Int("Diagnostics", "ExperimentABCycles", c.expAbCycles, 1, 4);
    c.gqMeasure = r.Bool("GpuQueue", "Measure", c.gqMeasure);
    c.gqToggleKey = r.Key("GpuQueue", "ToggleKey", c.gqToggleKey);
    c.hudEnabled = r.Bool("HUD", "Enabled", c.hudEnabled);
    c.hudShowKey = r.Key("HUD", "ShowKey", c.hudShowKey);
    c.hudStartupSec = r.Int("HUD", "StartupSeconds", c.hudStartupSec, 0, 120);
    return c;
}

// Names an earlier version used. They are not read (no silent alias): the warning says what to rename.
constexpr const char* kOldSection = "FSR";  // now [Upscaler]
struct RenamedKey {
    const char *section, *oldKey, *newKey;
};
constexpr RenamedKey kRenamedKeys[] = {{"Upscaler", "StartWithFsr", "StartOn"}};

void WarnUnknown(const IniText& ini, std::vector<std::string>* warnings) {
    bool oldSection = false;
    for (const IniText::Name& n : ini.UnknownNames()) {
        if (EqualNoCase(n.section, kOldSection)) {
            if (!oldSection)
                warnings->push_back(Format("ini: the [%s] section was renamed [Upscaler] (and its StartWithFsr key "
                                           "StartOn) - its settings are ignored until the section is renamed",
                                           n.section.c_str()));
            oldSection = true;
            continue;
        }
        const RenamedKey* renamed = nullptr;
        for (const RenamedKey& k : kRenamedKeys)
            if (EqualNoCase(n.section, k.section) && EqualNoCase(n.key, k.oldKey)) renamed = &k;
        if (renamed)
            warnings->push_back(Format("ini: [%s] %s was renamed %s - ignored", n.section.c_str(), n.key.c_str(),
                                       renamed->newKey));
        else
            warnings->push_back("ini: [" + n.section + "] " + n.key + " is not a setting of this version - ignored");
    }
}
}  // namespace

Config ParseConfig(std::string_view text, std::vector<std::string>* warnings) {
    IniText ini(text);
    Config c = ReadConfig(ini, warnings);
    if (warnings) WarnUnknown(ini, warnings);
    ResolveKeyClashes(c, warnings);
    return c;
}

std::vector<std::string> SettingsMissingFrom(std::string_view text) {
    IniText ini(text);
    ReadConfig(ini, nullptr);
    return ini.Absent();
}

LiveSettings ParseLiveSettings(std::string_view text, std::vector<std::string>* warnings) {
    IniText ini(text);
    Reader r(ini, warnings);
    return ReadLive(r);
}

Config LoadConfig(const std::wstring& iniPath, IniReport* report) {
    std::string text;
    const bool found = ReadIniFile(iniPath, &text);
    if (report) report->found = found;
    return ParseConfig(found ? text : std::string(), report ? &report->warnings : nullptr);
}

namespace {

bool SameName(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    return true;
}

// The section name of a "[name]" line, or nullopt.
std::optional<std::string_view> SectionOf(std::string_view line) {
    const std::string_view t = Trim(line);
    if (t.size() < 2 || t.front() != '[') return std::nullopt;
    const size_t end = t.find(']');
    if (end == std::string_view::npos) return std::nullopt;
    return Trim(t.substr(1, end - 1));
}

}  // namespace

std::string SetIniValue(std::string_view text, std::string_view section, std::string_view key, std::string_view value) {
    const std::string eol = text.find("\r\n") != std::string_view::npos ? "\r\n" : "\n";
    struct Line {
        std::string_view body, end;  // the line without and with its line end
    };
    std::vector<Line> lines;
    for (size_t pos = 0; pos < text.size();) {
        size_t nl = text.find('\n', pos);
        const size_t stop = nl == std::string_view::npos ? text.size() : nl + 1;
        std::string_view all = text.substr(pos, stop - pos);
        std::string_view body = all;
        while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.remove_suffix(1);
        lines.push_back({body, all.substr(body.size())});
        pos = stop;
    }
    std::string out;
    out.reserve(text.size() + key.size() + value.size() + 16);
    bool inSection = false, found = false, sectionSeen = false;
    size_t insertAt = std::string::npos;  // in `out`: after the section's last non-blank line
    for (const Line& l : lines) {
        if (const auto s = SectionOf(l.body)) {
            inSection = SameName(*s, section);
            sectionSeen = sectionSeen || inSection;
        } else if (inSection) {
            const std::string_view t = Trim(l.body);
            const size_t eq = l.body.find('=');
            if (!t.empty() && t.front() != ';' && t.front() != '#' && eq != std::string_view::npos &&
                SameName(Trim(l.body.substr(0, eq)), key)) {
                std::string_view rest = l.body.substr(eq + 1);
                size_t lead = 0;
                while (lead < rest.size() && (rest[lead] == ' ' || rest[lead] == '\t')) ++lead;
                size_t comment = rest.find_first_of(";#", lead);
                out.append(l.body.substr(0, eq + 1 + lead));
                out.append(value);
                if (comment != std::string_view::npos) {
                    size_t ws = comment;
                    while (ws > lead && (rest[ws - 1] == ' ' || rest[ws - 1] == '\t')) --ws;
                    out.append(ws == comment ? std::string_view(" ") : rest.substr(ws, comment - ws));
                    out.append(rest.substr(comment));
                }
                out.append(l.end);
                found = true;
                insertAt = out.size();
                continue;
            }
        }
        out.append(l.body);
        out.append(l.end);
        if (inSection && !Trim(l.body).empty()) insertAt = out.size();
    }
    if (found) return out;
    const std::string line = std::string(key) + "=" + std::string(value) + eol;
    if (sectionSeen && insertAt != std::string::npos) {
        // after that line's end (a last line without one gets it first)
        out.insert(insertAt, insertAt > 0 && out[insertAt - 1] != '\n' ? eol + line : line);
        return out;
    }
    if (!out.empty() && out.back() != '\n') out.append(eol);
    if (!out.empty()) out.append(eol);
    out.append("[").append(section).append("]").append(eol).append(line);
    return out;
}

bool SaveUpscalerState(const std::wstring& path, bool on, const char* mode, std::string* error) {
    std::string raw;
    {
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            if (error) *error = "cannot open the ini (error " + std::to_string(GetLastError()) + ")";
            return false;
        }
        LARGE_INTEGER size{};
        bool ok = GetFileSizeEx(f, &size) && size.QuadPart < (16 << 20);
        if (ok && size.QuadPart > 0) {
            raw.resize(static_cast<size_t>(size.QuadPart));
            DWORD got = 0;
            ok = ReadFile(f, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr) != FALSE &&
                 got == raw.size();
        }
        CloseHandle(f);
        if (!ok) {
            if (error) *error = "cannot read the ini";
            return false;
        }
    }
    if (raw.size() >= 2 && ((static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) ||
                            (static_cast<uint8_t>(raw[0]) == 0xFE && static_cast<uint8_t>(raw[1]) == 0xFF))) {
        if (error) *error = "the ini is saved as UTF-16 (save it as UTF-8 or ANSI to let the mod update it)";
        return false;
    }
    const bool bom = raw.size() >= 3 && raw.compare(0, 3, "\xEF\xBB\xBF") == 0;
    std::string text = SetIniValue(std::string_view(raw).substr(bom ? 3 : 0), "Upscaler", "StartOn", on ? "1" : "0");
    if (mode) text = SetIniValue(text, "Upscaler", "Mode", mode);
    if (bom) text.insert(0, "\xEF\xBB\xBF");
    if (text == raw) return true;
    const std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        if (error) *error = "cannot create OPWSUpscale.ini.tmp (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    DWORD put = 0;
    const bool wrote = WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &put, nullptr) != FALSE &&
                       put == text.size() && FlushFileBuffers(f) != FALSE;
    CloseHandle(f);
    if (!wrote || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        if (error) *error = "cannot replace the ini (error " + std::to_string(GetLastError()) + ")";
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

FileStamp StampOf(const std::wstring& path) {
    FileStamp s;
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return s;
    s.exists = true;
    s.size = static_cast<uint64_t>(a.nFileSizeHigh) << 32 | a.nFileSizeLow;
    s.writeTime = static_cast<uint64_t>(a.ftLastWriteTime.dwHighDateTime) << 32 | a.ftLastWriteTime.dwLowDateTime;
    return s;
}

bool ReloadGate::Poll(const FileStamp& now) {
    if (!(now == seen_)) {  // changed since the previous poll: maybe still being written
        seen_ = now;
        return false;
    }
    if (!now.exists || now == applied_) return false;
    applied_ = now;
    return true;
}

}  // namespace opwsu
