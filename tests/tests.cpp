// Offline tests.
//   opwsu_tests --unit            : config, frame statistics, GPU/CPU diagnosis, scale A/B logic, NGX result codes
//   opwsu_tests --exe <OPWS.exe>  : every signature resolves to exactly one match at its documented RVA in the
//                                   on-disk exe, and the instruction shapes the hooks rely on are there.
#include <windows.h>
#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <deque>
#include <random>
#include <thread>
#include <vector>
#include <optional>
#include <string>

#include "cmdbuf.h"
#include "config.h"
#include "cpuprof.h"
#include "cpusave.h"
#include "drawsort.h"
#include "expab.h"
#include "upscalerparams.h"
#include "gpuqueue.h"
#include "hudraster.h"
#include "inplace.h"
#include "engine.h"
#include "nearcode.h"
#include "ngx_abi.h"
#include "pattern.h"
#include "pe_image.h"
#include "perfstats.h"
#include "pinned.h"
#include "reproject.h"
#include "signatures.h"

using namespace opws;
using namespace opwsu;

namespace {
int g_failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

bool Near(double a, double b, double eps = 1e-6) { return std::fabs(a - b) < eps; }

// Writes `text` to a new temporary file (bytes as given) and returns its path.
std::wstring TempIni(const std::string& text) {
    wchar_t tmp[MAX_PATH], path[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    GetTempFileNameW(tmp, L"opu", 0, path);
    if (FILE* f = _wfopen(path, L"wb")) {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
    }
    return path;
}

// The live settings as main.cpp's ReloadLive gets them: the file read once, the copy parsed.
LiveSettings ReadLive(const std::wstring& ini) {
    std::string text;
    CHECK(ReadIniFile(ini, &text));
    return ParseLiveSettings(text, nullptr);
}

bool HasWarning(const std::vector<std::string>& w, const char* part) {
    return std::any_of(w.begin(), w.end(), [&](const std::string& s) { return s.find(part) != std::string::npos; });
}

void ValueParsingTests() {
    // keys: names, case, whitespace, inline comments
    CHECK(ParseKey("F9") == 0x78u);
    CHECK(ParseKey(" f1 ") == 0x70u);
    CHECK(ParseKey("F24") == 0x87u);
    CHECK(ParseKey("0x7A") == 0x7Au);
    CHECK(ParseKey("0X01") == 0x01u && ParseKey("0xfe") == 0xFEu);
    CHECK(ParseKey("none") == 0u && ParseKey("NONE") == 0u && ParseKey("") == 0u && ParseKey("  ; nothing") == 0u);
    CHECK(ParseKey("F2 ; GPU queue") == 0x71u && ParseKey("F10# upscaler") == 0x79u);
    CHECK(ParseKey("home") == 0x24u && ParseKey("End") == 0x23u && ParseKey("INSERT") == 0x2Du);
    CHECK(ParseKey("Delete") == 0x2Eu && ParseKey("pageup") == 0x21u && ParseKey("PageDown") == 0x22u);
    CHECK(ParseKey("Pause") == 0x13u && ParseKey("ScrollLock") == 0x91u);
    CHECK(ParseKey("a") == 0x41u && ParseKey("Z") == 0x5Au && ParseKey("f") == 0x46u && ParseKey("0") == 0x30u && ParseKey("9") == 0x39u);
    CHECK(ParseKey("Numpad0") == 0x60u && ParseKey("numpad9") == 0x69u);
    for (const char* bad : {"F25", "F0", "F1x", "0x", "0x0", "0xFF", "0x1FF", "banana", "PgUp", "Page Up", "Numpad",
                            "Numpad10", "-", "F-1", "0x-1", "AB"})
        CHECK(!ParseKey(bad).has_value());
    CHECK(KeyName(0x78) == "F9" && KeyName(0x7A) == "F11" && KeyName(0x87) == "F24");
    CHECK(KeyName(0x20) == "0x20" && KeyName(0xFE) == "0xFE" && KeyName(0) == "none");
    CHECK(KeyName(0x24) == "Home" && KeyName(0x21) == "PageUp" && KeyName(0x91) == "ScrollLock");
    CHECK(KeyName('A') == "A" && KeyName('5') == "5" && KeyName(0x65) == "Numpad5");
    for (uint32_t vk = 1; vk <= 0xFE; ++vk) CHECK(ParseKey(KeyName(vk)) == vk);  // every name reads back
    // switches
    for (const char* y : {"1", "true", "TRUE", "yes", "On", " on ", "1 ; comment", "yes#x"}) CHECK(ParseBool(y) == true);
    for (const char* n : {"0", "false", "No", "OFF", "0 ; off"}) CHECK(ParseBool(n) == false);
    for (const char* bad : {"", "2", "-1", "maybe", "1x", "enabled"}) CHECK(!ParseBool(bad).has_value());
    // numbers
    CHECK(ParseInt("5") == 5ll && ParseInt(" -3 ") == -3ll && ParseInt("+7") == 7ll && ParseInt("12 ; s") == 12ll);
    for (const char* bad : {"", "five", "5x", "5.5", "-", "1 2"}) CHECK(!ParseInt(bad).has_value());
    CHECK(Near(*ParseFloat("0.5"), 0.5) && Near(*ParseFloat("0,6"), 0.6) && Near(*ParseFloat("-2 ; x"), -2.0));
    CHECK(Near(*ParseFloat("3"), 3.0) && Near(*ParseFloat("1.0#c"), 1.0));
    for (const char* bad : {"", "abc", "0.6abc", "0.3 (thinner)", "inf", "nan", "1,2,3"}) CHECK(!ParseFloat(bad).has_value());
    CHECK(CleanValue("  F2 ; a ; b") == "F2" && CleanValue("x#y") == "x" && CleanValue("   ") == "");

    // the in-memory ini: comments, case, BOM, repeated keys, unknown keys
    {
        IniText ini("\xEF\xBB\xBF[Diagnostics]\r\n; comment\r\n# comment too\r\nPerfLog = 0 ; off\r\n"
                    "perflog=1\r\n[ upscaler ]\nMode=Balanced\nNoEquals\n=nokey\nTypo=1\n");
        const std::string* v = ini.Find("DIAGNOSTICS", "perfLog");
        CHECK(v && *v == "0 ; off");  // the first one wins; the comment is cut by the reader
        CHECK(ini.Find("Upscaler", "mode") && *ini.Find("Upscaler", "mode") == "Balanced");
        CHECK(!ini.Find("Upscaler", "ToggleKey") && !ini.Find("Other", "Mode"));
        const auto unknown = ini.Unknown();
        CHECK(unknown.size() == 1 && unknown[0] == "[upscaler] Typo");
        const auto names = ini.UnknownNames();
        CHECK(names.size() == 1 && names[0].section == "upscaler" && names[0].key == "Typo");
    }
    // values not used as written: one warning each, default (or bound) used
    {
        std::vector<std::string> w;
        const Config c = ParseConfig(
            "[Upscaler]\nEnabled=maybe\nStartOn=yes ; start on\nToggleKey=Insertt\nSharpness=0.5 ; sharper\n"
            "Mode=Ultra Quality\nModeKey=F12\n[Diagnostics]\nLogIntervalSec=five\nABTestCycles=99\n"
            "ABTestScale=0.1\n[GpuQueue]\nMode=3\nMaxRunwayMs=2 ; ms\n[Experiments]\nShadowDistance=10\n"
            "OceanLevels=2\nSmallObjectCull=-3\nSSR=off\nLodScale=0\n[Old]\nProbe=1\n",
            &w);
        CHECK(c.upscalerEnabled && c.upscalerStartOn && c.upscalerToggleKey == 0x79u && Near(c.upscalerSharpness, 0.5));
        CHECK(c.upscalerMode == static_cast<int>(UpscalerMode::Quality) && c.upscalerModeKey == 0x7Bu);
        CHECK(c.logIntervalSec == 5 && c.abCycles == 10 && Near(c.abScale, 0.25));
        CHECK(c.live.gqMode == 2 && Near(c.live.gqMaxRunwayMs, 2.0));
        CHECK(c.live.shadowDistance == 50.f && c.live.oceanLevels == 4 && c.live.smallObjectCull == 0.f && !c.live.ssr &&
              c.live.lodScale == 0.f);
        CHECK(HasWarning(w, "[Upscaler] Enabled=\"maybe\" is not a switch") && HasWarning(w, "using 1"));
        CHECK(HasWarning(w, "[Upscaler] ToggleKey=\"Insertt\" is not a key name") && HasWarning(w, "using F10"));
        CHECK(HasWarning(w, "[Upscaler] Mode=\"Ultra Quality\" is not a mode"));
        CHECK(HasWarning(w, "[Diagnostics] LogIntervalSec=\"five\" is not a whole number - using 5"));
        CHECK(HasWarning(w, "[Diagnostics] ABTestCycles=\"99\" is out of range 1..10 - using 10"));
        CHECK(HasWarning(w, "[Diagnostics] ABTestScale=\"0.1\" is out of range"));
        CHECK(HasWarning(w, "[GpuQueue] Mode=\"3\" is out of range 0..2 - using 2"));
        CHECK(HasWarning(w, "[Experiments] ShadowDistance=\"10\" is out of range") && HasWarning(w, "OceanLevels"));
        CHECK(HasWarning(w, "SmallObjectCull=\"-3\"") && HasWarning(w, "[Old] Probe is not a setting"));
        CHECK(!HasWarning(w, "StartOn") && !HasWarning(w, "Sharpness") && !HasWarning(w, "MaxRunwayMs") &&
              !HasWarning(w, "SSR") && !HasWarning(w, "LodScale"));
        CHECK(w.size() == 11);
        std::vector<std::string> none;
        ParseConfig("", &none);
        CHECK(none.empty());  // defaults: no clash, nothing to report
    }
    // [Upscaler]: every key is read, StartOn decides the state at start
    {
        std::vector<std::string> w;
        const Config c = ParseConfig("[Upscaler]\nEnabled=0\nStartOn=0\nToggleKey=F9\nSharpness=0.3\n"
                                     "Mode=Performance\nModeKey=F7\nSkipGameTaa=0\nInPlaceOutput=0\nOutlineFix=0\n"
                                     "OutlineThinning=0.5\nMipBias=0\nMipBiasOffset=1\n",
                                     &w);
        CHECK(w.empty());
        CHECK(!c.upscalerEnabled && !c.upscalerStartOn && c.upscalerToggleKey == 0x78u &&
              Near(c.upscalerSharpness, 0.3));
        CHECK(c.upscalerMode == static_cast<int>(UpscalerMode::Performance) && c.upscalerModeKey == 0x76u);
        CHECK(!c.live.skipGameTaa && !c.live.upscalerInPlace && !c.live.outlineFix && !c.live.mipBias);
        CHECK(Near(c.live.outlineThinning, 0.5) && Near(c.live.mipBiasOffset, 1.0));
        CHECK(ParseLiveSettings("[Upscaler]\nSkipGameTaa=0\n", nullptr) ==
              ParseConfig("[upscaler]\nskipgametaa=0\n", nullptr).live);
        CHECK(Config{}.upscalerStartOn && ParseConfig("[upscaler]\nstarton=yes\n", nullptr).upscalerStartOn);
        CHECK(!ParseConfig("[Upscaler]\nStartOn=off ; the game's TAA first\n", nullptr).upscalerStartOn);
    }
    // SaveState: the toggle/mode keys' choices written back in place
    {
        CHECK(Config{}.upscalerSaveState && !ParseConfig("[Upscaler]\nSaveState=0\n", nullptr).upscalerSaveState);
        const std::string ini = "; head\r\n[GpuQueue]\r\nMode=1\r\n\r\n[Upscaler]\r\n; StartOn comment\r\n"
                                "StartOn = 0 ; the game's TAA\r\nMode=Quality\r\n\r\n[HUD]\r\nEnabled=1\r\n";
        std::string s = SetIniValue(ini, "Upscaler", "StartOn", "1");
        s = SetIniValue(s, "upscaler", "mode", "Performance");
        CHECK(s == "; head\r\n[GpuQueue]\r\nMode=1\r\n\r\n[Upscaler]\r\n; StartOn comment\r\n"
                   "StartOn = 1 ; the game's TAA\r\nMode=Performance\r\n\r\n[HUD]\r\nEnabled=1\r\n");
        CHECK(SetIniValue(s, "Upscaler", "StartOn", "1") == s);  // unchanged: same text
        const Config c = ParseConfig(s, nullptr);
        CHECK(c.upscalerStartOn && c.upscalerMode == static_cast<int>(UpscalerMode::Performance) && c.live.gqMode == 1);
        // missing key: after the section's last line (before the blank line); missing section: appended
        CHECK(SetIniValue("[Upscaler]\nEnabled=1\n\n[HUD]\n", "Upscaler", "StartOn", "1") ==
              "[Upscaler]\nEnabled=1\nStartOn=1\n\n[HUD]\n");
        CHECK(SetIniValue("[Upscaler]\nEnabled=1", "Upscaler", "StartOn", "0") == "[Upscaler]\nEnabled=1\nStartOn=0\n");
        CHECK(SetIniValue("[HUD]\nEnabled=1\n", "Upscaler", "StartOn", "1") == "[HUD]\nEnabled=1\n\n[Upscaler]\nStartOn=1\n");
        CHECK(SetIniValue("", "Upscaler", "StartOn", "1") == "[Upscaler]\nStartOn=1\n");
        // a commented-out key and the same key in another section are left alone
        CHECK(SetIniValue("[Upscaler]\n;StartOn=0\nStartOn=0#x\n", "Upscaler", "StartOn", "1") ==
              "[Upscaler]\n;StartOn=0\nStartOn=1 #x\n");
        // the file round trip (temporary copy)
        const std::wstring path = TempIni("\xEF\xBB\xBF[Upscaler]\r\nStartOn=0\r\nMode=Quality\r\n");
        std::string error;
        CHECK(SaveUpscalerState(path, true, "UltraPerformance", &error));
        std::string back;
        CHECK(ReadIniFile(path, &back));
        const Config r = ParseConfig(back, nullptr);
        CHECK(r.upscalerStartOn && r.upscalerMode == static_cast<int>(UpscalerMode::UltraPerformance));
        CHECK(SaveUpscalerState(path, false, nullptr, &error));
        CHECK(ReadIniFile(path, &back) && !ParseConfig(back, nullptr).upscalerStartOn &&
              ParseConfig(back, nullptr).upscalerMode == static_cast<int>(UpscalerMode::UltraPerformance));
        DeleteFileW(path.c_str());
        CHECK(!SaveUpscalerState(path, true, nullptr, &error) && !error.empty());  // missing file: an error
    }
    // names of earlier versions are not read: the old [FSR] section gets one warning naming [Upscaler], the old
    // StartWithFsr key one naming StartOn; other unknown keys still get their own warning
    {
        std::vector<std::string> w;
        const Config c =
            ParseConfig("[FSR]\nEnabled=0\nStartWithFsr=0\nToggleKey=F9\nSkipGameTaa=0\n[HUD]\nTypo=1\n", &w);
        CHECK(c == Config{});
        CHECK(w.size() == 2 && w[0] == "ini: the [FSR] section was renamed [Upscaler] (and its StartWithFsr key "
                                       "StartOn) - its settings are ignored until the section is renamed");
        CHECK(w[1] == "ini: [HUD] Typo is not a setting of this version - ignored");
        std::vector<std::string> lower;
        ParseConfig("[ fsr ]\nMode=Balanced\n", &lower);
        CHECK(lower.size() == 1 && HasWarning(lower, "the [fsr] section was renamed [Upscaler]"));
        std::vector<std::string> key;
        const Config k = ParseConfig("[Upscaler]\nStartWithFsr=0\nToggleKey=F9\n", &key);
        CHECK(k.upscalerStartOn && k.upscalerToggleKey == 0x78u);
        CHECK(key.size() == 1 && key[0] == "ini: [Upscaler] StartWithFsr was renamed StartOn - ignored");
        CHECK(ParseLiveSettings("[FSR]\nSkipGameTaa=0\n", nullptr) == LiveSettings{});
        std::vector<std::string> empty;
        ParseConfig("[FSR]\n; nothing in it\n", &empty);
        CHECK(empty.empty());  // a section without keys has nothing to ignore
    }
    // hotkey clashes: the later key of the priority order is unbound, once per key
    {
        const auto& p = HotkeyPriority();
        CHECK(p.size() == 9 && std::string(p[0].section) == "Upscaler" && std::string(p[0].key) == "ToggleKey");
        std::vector<std::string> w;
        const Config c = ParseConfig("[CPU]\nToggleKey=F10\n[Upscaler]\nModeKey=f10\n[GpuQueue]\nToggleKey=Home\n"
                                     "[Diagnostics]\nABTestKey=F8\nExperimentABKey=0x77\n[Validation]\n"
                                     "ValidateKey=F8\n",
                                     &w);
        CHECK(c.upscalerToggleKey == 0x79u && c.upscalerModeKey == 0 && c.cpuToggleKey == 0);
        CHECK(c.hudShowKey == 0x24u && c.gqToggleKey == 0);
        CHECK(c.validateKey == 0x77u && c.abKey == 0 && c.expAbKey == 0);  // F8 = 0x77
        CHECK(HasWarning(
            w, "[Upscaler] ModeKey=F10 is already used by [Upscaler] ToggleKey - [Upscaler] ModeKey is unbound"));
        CHECK(HasWarning(w, "[CPU] ToggleKey=F10 is already used by [Upscaler] ToggleKey"));
        CHECK(HasWarning(w, "[GpuQueue] ToggleKey=Home is already used by [HUD] ShowKey"));
        CHECK(HasWarning(w, "[Diagnostics] ExperimentABKey=F8 is already used by [Validation] ValidateKey"));
        CHECK(w.size() == 5);
        Config d;
        std::vector<std::string> dw;
        ResolveKeyClashes(d, &dw);
        CHECK(dw.empty());
        for (size_t i = 0; i < p.size(); ++i)  // the defaults never clash
            for (size_t j = i + 1; j < p.size(); ++j) CHECK(!(d.*p[i].field) || d.*p[i].field != d.*p[j].field);
    }
    // files: missing, UTF-16 with a BOM
    {
        IniReport r;
        const Config c = LoadConfig(L"Z:\\no\\such\\dir\\OPWSUpscale.ini", &r);
        CHECK(!r.found && r.warnings.empty() && c.upscalerToggleKey == 0x79u);
        std::string u16 = "\xFF\xFE";
        for (const char ch : std::string("[Upscaler]\r\nToggleKey=F12\r\n")) u16 += {ch, '\0'};
        const std::wstring path = TempIni(u16);
        IniReport r2;
        CHECK(LoadConfig(path, &r2).upscalerToggleKey == 0x7Bu && r2.found && r2.warnings.empty());
        DeleteFileW(path.c_str());
    }
}

// The live reload reads a changed ini only once its size and write time held for two polls.
void ReloadGateTests() {
    const FileStamp a{true, 100, 1}, b{true, 0, 2}, c{true, 120, 3}, gone{};
    ReloadGate g;
    g.Reset(a);
    CHECK(!g.Poll(a) && !g.Poll(a));  // unchanged: nothing to do
    CHECK(!g.Poll(b));                // truncated by an editor: not read yet
    CHECK(!g.Poll(c));                // written: still changing
    CHECK(g.Poll(c));                 // the same at two polls: read once
    CHECK(!g.Poll(c));
    CHECK(!g.Poll(gone) && !g.Poll(gone));  // deleted (an editor's replace): never applied
    CHECK(!g.Poll(c));                       // back as it was applied: nothing new
    CHECK(!g.Poll(a) && g.Poll(a));
    // the stamp of a real file follows its size; a missing file has none
    const std::wstring path = TempIni("[Upscaler]\nMode=Quality\n");
    const FileStamp s1 = StampOf(path);
    CHECK(s1.exists && s1.size == 24 && s1.writeTime != 0);
    if (FILE* f = _wfopen(path.c_str(), L"ab")) {
        std::fputs("Sharpness=0.5\n", f);
        std::fclose(f);
    }
    CHECK(StampOf(path).size == 38 && !(StampOf(path) == s1));
    DeleteFileW(path.c_str());
    CHECK(!StampOf(path).exists);
}

// The shipped dist/OPWSUpscale.ini, read by the real parser: every value reads without a warning, every setting is
// in it, no unknown key, and it equals the code defaults (the release defaults live in one place).
void DistIniTests() {
    std::string text;
    CHECK(ReadIniFile(OPWSU_DIST_INI, &text));
    std::vector<std::string> warnings;
    const Config dist = ParseConfig(text, &warnings);
    for (const auto& w : warnings) std::printf("FAIL dist ini: %s\n", w.c_str());
    CHECK(warnings.empty());
    for (const auto& k : SettingsMissingFrom(text)) std::printf("FAIL dist ini: %s missing\n", k.c_str());
    CHECK(SettingsMissingFrom(text).empty());
    CHECK(dist == Config{});
    CHECK(dist.live == LiveSettings{} && ParseLiveSettings(text, nullptr) == LiveSettings{});
    // the player keys are bound, the developer tools and the diagnostics are off
    CHECK(dist.upscalerToggleKey == 0x79u && dist.upscalerModeKey == 0x7Au && dist.hudShowKey == 0x24u);
    CHECK(!dist.gqToggleKey && !dist.cpuToggleKey && !dist.expAbKey && !dist.expToggleKey && !dist.validateKey &&
          !dist.abKey);
    CHECK(!dist.perfLog && !dist.passTimers && !dist.passDetail && !dist.engineStats && !dist.cpuDetail &&
          !dist.gqMeasure && !dist.live.pipelineStats && !dist.live.geometryStats);
    CHECK(dist.upscalerEnabled && dist.live.gqMode == 1 && dist.live.quietGpuWait && dist.live.assetYieldSleep);
    // [Experiments] all at the game's values
    const LiveSettings& l = dist.live;
    CHECK(l.shadowDistance == 0.f && l.shadowLastSplit == 0.f && l.smallObjectCull == 0.f && l.ssr && l.ao && l.dof &&
          l.oceanLevels == 0 && l.lodScale == 0.f && !l.directDraw && !l.fullPrepass && !l.stateSort);
    // plain ASCII, starting with a comment line (a BOM before a section header would hide that section from the
    // Windows profile API that older tools use), CRLF line ends
    CHECK(!text.empty() && text[0] == ';');
    // every line: blank, a comment, "[Section]" or "Key=value"
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        std::string line = text.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const bool ok = line.empty() || line[0] == ';' ||
                        (line[0] == '[' && line.back() == ']' && line.find(' ') == std::string::npos) ||
                        (line[0] != '[' && line.find('=') != std::string::npos && line.find('=') > 0);
        if (!ok) std::printf("FAIL dist ini line: %s\n", line.c_str());
        CHECK(ok);
        at = end + 1;
    }
    CHECK(std::all_of(text.begin(), text.end(),
                      [](char ch) { return ch == '\r' || ch == '\n' || (ch >= 0x20 && ch < 0x7F); }));
}

// [HUD] (1.0.0): Enabled, ShowKey and StartupSeconds at startup; Position, Scale, Toasts and ToastSeconds are live.
void HudConfigTests(const Config& d) {
    CHECK(d.hudEnabled && d.hudShowKey == 0x24u && d.hudStartupSec == 10);
    CHECK(d.live.hudPosition == static_cast<int>(hud::Corner::TopLeft) && d.live.hudScale == 0 && d.live.hudToasts &&
          Near(d.live.hudToastSec, 2.5));
    {
        std::vector<std::string> w;
        const std::string text = "[HUD]\nEnabled=0\nShowKey=End\nStartupSeconds=0\nPosition=Bottom Right\nScale=3\n"
                                 "Toasts=off\nToastSeconds=1,5 ; short\n";
        const Config h = ParseConfig(text, &w);
        CHECK(w.empty() && !h.hudEnabled && h.hudShowKey == 0x23u && h.hudStartupSec == 0);
        CHECK(h.live.hudPosition == static_cast<int>(hud::Corner::BottomRight) && h.live.hudScale == 3 &&
              !h.live.hudToasts && Near(h.live.hudToastSec, 1.5));
        CHECK(ParseLiveSettings(text, nullptr) == h.live);  // the live reload reads the same
        for (const char* corner : {"TopLeft", "topright", "BOTTOMLEFT"}) {
            const LiveSettings l = ParseLiveSettings(std::string("[HUD]\nPosition=") + corner + "\n", nullptr);
            CHECK(l.hudPosition == static_cast<int>(*hud::ParseCorner(corner)) && !(l == h.live));
        }
        LiveSettings x = h.live;
        x.hudScale = 2;
        CHECK(!(x == h.live));
        x = h.live;
        x.hudToastSec = 3.f;
        CHECK(!(x == h.live));
    }
    {
        std::vector<std::string> w;
        const Config h = ParseConfig(
            "[HUD]\nPosition=Middle\nScale=7\nStartupSeconds=500\nToastSeconds=0\nToasts=2\nShowKey=F10\n", &w);
        CHECK(h.live.hudPosition == 0 && h.live.hudScale == 4 && h.hudStartupSec == 120 &&
              Near(h.live.hudToastSec, 0.5) && h.live.hudToasts && h.hudShowKey == 0);
        CHECK(HasWarning(w, "[HUD] Position=\"Middle\" is not a corner") &&
              HasWarning(w, "[HUD] Scale=\"7\" is out of range") &&
              HasWarning(w, "[HUD] StartupSeconds=\"500\" is out of range") &&
              HasWarning(w, "[HUD] ToastSeconds=\"0\" is out of range") &&
              HasWarning(w, "[HUD] Toasts=\"2\" is not a switch") &&
              HasWarning(w, "[HUD] ShowKey=F10 is already used by [Upscaler] ToggleKey"));
        CHECK(ParseConfig("[HUD]\nScale=-1\n", nullptr).live.hudScale == 0);
        CHECK(ParseConfig("[HUD]\nShowKey=none\n", nullptr).hudShowKey == 0);
    }
}

void ConfigTests() {
    ValueParsingTests();
    ReloadGateTests();
    DistIniTests();
    wchar_t tmp[MAX_PATH], ini[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    GetTempFileNameW(tmp, L"opu", 0, ini);
    const Config d = LoadConfig(ini);  // empty file: defaults
    // release defaults: player keys bound (F10, F11, Home), developer keys none, diagnostics off, features on
    CHECK(!d.perfLog && d.logIntervalSec == 5 && d.abKey == 0 && Near(d.abScale, 0.5f) && d.abCycles == 3);
    CHECK(d.abWindowSec == 5 && d.hudShowKey == 0x24u);
    CHECK(d.validateKey == 0 && d.validatePairs == 8);
    CHECK(d.upscalerEnabled && d.upscalerStartOn && d.upscalerToggleKey == 0x79 && d.upscalerSharpness == 0.f);
    CHECK(d.upscalerMode == static_cast<int>(UpscalerMode::Quality) && d.upscalerModeKey == 0x7A);
    CHECK(!d.passTimers && !d.passDetail && !d.engineStats && !d.cpuDetail && !d.gqMeasure);
    CHECK(d.expAbKey == 0 && d.expToggleKey == 0 && d.cpuToggleKey == 0 && d.gqToggleKey == 0);
    CHECK(d.live == LiveSettings{} && d.live.skipGameTaa && d.live.outlineFix && d.live.mipBias);
    CHECK(d.live.quietGpuWait && d.live.assetYieldSleep && d.live.gqMode == 1 && d.live.upscalerInPlace);
    CHECK(Near(d.live.outlineThinning, 0.25f) && d.live.mipBiasOffset == 0.f);
    WritePrivateProfileStringW(L"Diagnostics", L"PerfLog", L"1", ini);
    WritePrivateProfileStringW(L"Diagnostics", L"LogIntervalSec", L"500", ini);  // clamped to 60
    WritePrivateProfileStringW(L"Diagnostics", L"ABTestKey", L"F10", ini);
    WritePrivateProfileStringW(L"Diagnostics", L"ABTestScale", L"0.1", ini);    // clamped to 0.25
    WritePrivateProfileStringW(L"Diagnostics", L"ABTestCycles", L"2", ini);
    WritePrivateProfileStringW(L"Validation", L"ValidateKey", L"none", ini);
    WritePrivateProfileStringW(L"Validation", L"ValidatePairs", L"99", ini);  // clamped to 30
    WritePrivateProfileStringW(L"Upscaler", L"Enabled", L"0", ini);
    WritePrivateProfileStringW(L"Upscaler", L"StartOn", L"0", ini);
    WritePrivateProfileStringW(L"Upscaler", L"ToggleKey", L"F11", ini);
    WritePrivateProfileStringW(L"Upscaler", L"Sharpness", L"1.5", ini);  // clamped to 1
    WritePrivateProfileStringW(L"Upscaler", L"Mode", L"ultraperformance", ini);
    WritePrivateProfileStringW(L"Upscaler", L"ModeKey", L"F6", ini);
    WritePrivateProfileStringW(L"Upscaler", L"SkipGameTaa", L"0", ini);
    WritePrivateProfileStringW(L"Upscaler", L"OutlineFix", L"0", ini);
    WritePrivateProfileStringW(L"Upscaler", L"OutlineThinning", L"0.9", ini);  // clamped to 0.6
    WritePrivateProfileStringW(L"Upscaler", L"MipBias", L"0", ini);
    WritePrivateProfileStringW(L"Upscaler", L"MipBiasOffset", L"-0,5", ini);
    WritePrivateProfileStringW(L"Diagnostics", L"PassTimers", L"1", ini);
    const Config c = LoadConfig(ini);
    CHECK(c.passTimers && !c.live.skipGameTaa && !c.live.outlineFix && !c.live.mipBias);
    CHECK(Near(c.live.outlineThinning, 0.6f) && Near(c.live.mipBiasOffset, -0.5f));
    CHECK(ReadLive(ini) == c.live);
    CHECK(c.live.quietGpuWait && c.live.assetYieldSleep && c.cpuToggleKey == 0);  // [CPU] defaults
    WritePrivateProfileStringW(L"CPU", L"QuietGpuWait", L"0", ini);
    WritePrivateProfileStringW(L"CPU", L"ToggleKey", L"F3", ini);
    CHECK(!ReadLive(ini).quietGpuWait && ReadLive(ini).assetYieldSleep &&
          LoadConfig(ini).cpuToggleKey == 0x72u);
    // [Experiments]: 0 = the game's value, otherwise clamped into the working range
    CHECK(d.live.shadowDistance == 0.f && d.live.shadowLastSplit == 0.f && d.live.smallObjectCull == 0.f &&
          d.live.ssr && d.live.ao && d.live.dof && d.live.oceanLevels == 0 && !d.live.pipelineStats);
    WritePrivateProfileStringW(L"Experiments", L"ShadowDistance", L"10", ini);   // -> 50
    WritePrivateProfileStringW(L"Experiments", L"LodScale", L"3", ini);          // -> 2
    WritePrivateProfileStringW(L"Experiments", L"ShadowLastSplit", L"0,5", ini);
    WritePrivateProfileStringW(L"Experiments", L"SmallObjectCull", L"-3", ini);  // -> 0 (off)
    WritePrivateProfileStringW(L"Experiments", L"SSR", L"0", ini);
    WritePrivateProfileStringW(L"Experiments", L"OceanLevels", L"2", ini);       // -> 4
    WritePrivateProfileStringW(L"Diagnostics", L"PipelineStats", L"1", ini);
    const LiveSettings ex = ReadLive(ini);
    CHECK(ex.shadowDistance == 50.f && Near(ex.shadowLastSplit, 0.5f) && ex.smallObjectCull == 0.f && !ex.ssr &&
          ex.ao && ex.oceanLevels == 4 && ex.pipelineStats && ex.lodScale == 2.f);
    // 0.11.0: [Experiments] DirectDraw / FullPrepass / StateSort, [Diagnostics] GeometryStats: off by default, any
    // non-zero value is 1
    CHECK(!d.live.directDraw && !d.live.fullPrepass && !d.live.stateSort && !d.live.geometryStats);
    CHECK(!ex.directDraw && !ex.fullPrepass && !ex.stateSort && !ex.geometryStats);
    WritePrivateProfileStringW(L"Experiments", L"DirectDraw", L"1", ini);
    WritePrivateProfileStringW(L"Experiments", L"FullPrepass", L"on", ini);
    WritePrivateProfileStringW(L"Experiments", L"StateSort", L"0", ini);
    WritePrivateProfileStringW(L"Diagnostics", L"GeometryStats", L"1", ini);
    {
        const LiveSettings g = ReadLive(ini);
        CHECK(g.directDraw && g.fullPrepass && !g.stateSort && g.geometryStats);
        CHECK(LoadConfig(ini).live == g);
        WritePrivateProfileStringW(L"Experiments", L"StateSort", L"1", ini);
        CHECK(ReadLive(ini).stateSort && !(ReadLive(ini) == g));  // a change is seen (live reload)
        for (bool LiveSettings::*f : {&LiveSettings::directDraw, &LiveSettings::fullPrepass, &LiveSettings::stateSort,
                                      &LiveSettings::geometryStats}) {
            LiveSettings x = g;
            x.*f = !(x.*f);
            CHECK(!(x == g));
        }
        for (const wchar_t* k : {L"DirectDraw", L"FullPrepass", L"StateSort"})
            WritePrivateProfileStringW(L"Experiments", k, nullptr, ini);
        WritePrivateProfileStringW(L"Diagnostics", L"GeometryStats", nullptr, ini);
        const LiveSettings back = ReadLive(ini);
        CHECK(!back.directDraw && !back.fullPrepass && !back.stateSort && !back.geometryStats);
    }
    WritePrivateProfileStringW(L"Experiments", L"ShadowDistance", L"900", ini);  // -> 200 (never above the game's)
    WritePrivateProfileStringW(L"Experiments", L"LodScale", L"0.1", ini);        // -> 0.5
    {
        const LiveSettings hi = ReadLive(ini);
        CHECK(hi.shadowDistance == 200.f && hi.lodScale == 0.5f);
    }
    WritePrivateProfileStringW(L"Experiments", L"ShadowDistance", L"10", ini);
    WritePrivateProfileStringW(L"Experiments", L"LodScale", L"3", ini);
    CHECK(!(ex == c.live));
    CHECK(d.expAbWindowSec == 4 && d.expAbCycles == 2);
    CHECK(c.validateKey == 0 && c.validatePairs == 30);
    CHECK(!c.upscalerEnabled && !c.upscalerStartOn && c.upscalerToggleKey == 0x7A && c.upscalerSharpness == 1.f);
    CHECK(c.upscalerMode == static_cast<int>(UpscalerMode::UltraPerformance) && c.upscalerModeKey == 0x75);
    CHECK(c.perfLog && c.logIntervalSec == 60 && c.abKey == 0x79 && Near(c.abScale, 0.25f) && c.abCycles == 2);
    WritePrivateProfileStringW(L"Diagnostics", L"ABTestScale", L"0,6", ini);  // decimal comma
    CHECK(Near(LoadConfig(ini).abScale, 0.6f));
    WritePrivateProfileStringW(L"Diagnostics", L"ABTestKey", L"nonsense", ini);  // malformed: default kept
    WritePrivateProfileStringW(L"Diagnostics", L"ABTestScale", L"0.6abc", ini);
    const Config e = LoadConfig(ini);
    CHECK(e.abKey == 0 && Near(e.abScale, 0.5f));
    // [GpuQueue] (0.10.0): defaults, values, clamping; the live ones are part of LiveSettings
    CHECK(d.live.gqMode == 1 && d.live.gqMaxFrameLatency == 1 && d.live.gqReleaseAt == 0 &&
          Near(d.live.gqMaxRunwayMs, 1.0) && !d.gqMeasure && d.gqToggleKey == 0);
    WritePrivateProfileStringW(L"GpuQueue", L"Mode", L"2", ini);
    WritePrivateProfileStringW(L"GpuQueue", L"MaxFrameLatency", L"3", ini);
    WritePrivateProfileStringW(L"GpuQueue", L"ReleaseAt", L"1", ini);
    WritePrivateProfileStringW(L"GpuQueue", L"MaxRunwayMs", L"2,5", ini);
    WritePrivateProfileStringW(L"GpuQueue", L"Measure", L"1", ini);
    WritePrivateProfileStringW(L"GpuQueue", L"ToggleKey", L"F2", ini);
    {
        const Config g = LoadConfig(ini);
        CHECK(g.live.gqMode == 2 && g.live.gqMaxFrameLatency == 3 && g.live.gqReleaseAt == 1 &&
              Near(g.live.gqMaxRunwayMs, 2.5) && g.gqMeasure && g.gqToggleKey == 0x71u);
        CHECK(ReadLive(ini) == g.live);
        LiveSettings other = g.live;
        other.gqReleaseAt = 0;
        CHECK(!(other == g.live));
    }
    WritePrivateProfileStringW(L"GpuQueue", L"Mode", L"7", ini);             // -> 2
    WritePrivateProfileStringW(L"GpuQueue", L"MaxFrameLatency", L"0", ini);  // -> 1
    WritePrivateProfileStringW(L"GpuQueue", L"ReleaseAt", L"5", ini);        // -> 1
    WritePrivateProfileStringW(L"GpuQueue", L"MaxRunwayMs", L"0", ini);      // -> 0.1
    {
        const LiveSettings g = ReadLive(ini);
        CHECK(g.gqMode == 2 && g.gqMaxFrameLatency == 1 && g.gqReleaseAt == 1 && Near(g.gqMaxRunwayMs, 0.1));
    }
    WritePrivateProfileStringW(L"GpuQueue", L"Mode", L"-1", ini);            // -> 0
    WritePrivateProfileStringW(L"GpuQueue", L"MaxFrameLatency", L"9", ini);  // -> 3
    WritePrivateProfileStringW(L"GpuQueue", L"MaxRunwayMs", L"99", ini);     // -> 10
    {
        const LiveSettings g = ReadLive(ini);
        CHECK(g.gqMode == 0 && g.gqMaxFrameLatency == 3 && Near(g.gqMaxRunwayMs, 10.0));
    }
    // [Upscaler] InPlaceOutput (0.10.0, live): on by default
    CHECK(d.live.upscalerInPlace && ReadLive(ini).upscalerInPlace);
    WritePrivateProfileStringW(L"Upscaler", L"InPlaceOutput", L"0", ini);
    {
        const LiveSettings off = ReadLive(ini);
        CHECK(!off.upscalerInPlace && LoadConfig(ini).live == off);
        LiveSettings on = off;
        on.upscalerInPlace = true;
        CHECK(!(on == off));
    }
    WritePrivateProfileStringW(L"Upscaler", L"InPlaceOutput", L"1", ini);
    CHECK(ReadLive(ini).upscalerInPlace);
    DeleteFileW(ini);
    HudConfigTests(d);
}

void PerfWindowTests() {
    PerfWindow w;
    CHECK(w.frames() == 0 && w.fps() == 0 && w.avgFrameMs() == 0);
    w.Add({0, 1, 2, 3, 1.f});  // first frame has no duration: ignored
    CHECK(w.frames() == 0);
    w.Add({8000, 7.f, 7.5f, 2.f, 1.f, 1.f, 0.5f});
    w.Add({12000, 7.f, 8.5f, 4.f, 0.65f, 3.f, 1.5f});
    CHECK(w.frames() == 2);
    CHECK(Near(w.fps(), 100.0));  // 2 frames in 20 ms
    CHECK(Near(w.avgFrameMs(), 10.0));
    CHECK(Near(w.worstFrameMs(), 12.0));
    CHECK(Near(w.avgGpuMinMs(), 7.0) && Near(w.avgGpuMaxMs(), 8.0) && Near(w.avgRhiMs(), 3.0));
    CHECK(Near(w.minScale(), 0.65f) && Near(w.maxScale(), 1.f));
    CHECK(Near(w.avgWaitMs(), 2.0) && Near(w.avgPresentMs(), 1.0));
}

void DiagnoseTests() {
    const ThreadLoad hot{"main", 97.0}, cool{"main", 40.0};
    using T = FrameTimings;
    CHECK(Diagnose(0, 0, T{}, 165, nullptr) == Bound::NoData);
    CHECK(Diagnose(164.0, 6.1, T{3.0, 0}, 165, &hot) == Bound::AtCap);      // within 3% of the cap
    CHECK(Diagnose(125.0, 8.0, T{3.0, 3.0}, 165, &hot) == Bound::CpuThread); // a saturated thread is decisive
    CHECK(Diagnose(60.0, 16.7, T{0.3, 9.0}, 165, &cool) == Bound::BlockedInPresent);  // DXGI throttling: GPU behind
    CHECK(Diagnose(100.0, 10.0, T{4.0, 0.5}, 165, &cool) == Bound::WaitsForRhi);
    CHECK(Diagnose(100.0, 10.0, T{4.0, 3.0}, 165, &cool) == Bound::WaitsForRhi);  // wait dominates
    CHECK(Diagnose(100.0, 10.0, T{2.4, 2.4}, 165, &cool) == Bound::Unclear);      // each < 25% of the frame
    CHECK(Diagnose(100.0, 10.0, T{4.0, 0}, 165, nullptr) == Bound::WaitsForRhi);
    CHECK(Diagnose(100.0, 10.0, std::nullopt, 165, &cool) == Bound::NoTiming);    // timing hooks not installed
    CHECK(Diagnose(125.0, 8.0, T{0.5, 0.5}, 165, nullptr) == Bound::Unclear);
    CHECK(Diagnose(125.0, 8.0, T{0.5, 0.5}, 0, &cool) == Bound::Unclear);     // unknown cap: never "at cap"
    CHECK(Diagnose(125.0, 8.0, T{0.5, 0.5}, 30, &cool) == Bound::Unclear);    // stale target below the FPS: not a cap
}

// 2 cycles of 1 s windows; native frames take 8 ms (125 FPS), test frames 6.25 ms (160 FPS). Like the engine, a returned
// scale is applied 2 frames later, and the 2 frames after each change take 50 ms (render-target transition).
std::optional<AbResult> SimulateAb(int64_t settleUs) {
    ScaleAB ab(0.5f, 2, 1'000'000, settleUs);
    ab.Start(0, 0);
    std::deque<float> pending{1.f, 1.f};
    float applied = 1.f;
    int transition = 0;
    int64_t t = 0;
    while (ab.active() && t < 10'000'000) {
        const int64_t dt = transition > 0 ? 50'000 : (applied < 1.f ? 6250 : 8000);
        if (transition > 0) --transition;
        t += dt;
        const float next = ab.OnFrame(t, dt);
        if (ab.active()) CHECK(next == 1.f || next == 0.5f);
        else CHECK(next == 0.f);  // finished: back to the game's own scale
        pending.push_back(next > 0.f ? next : 1.f);
        const float s = pending.front();
        pending.pop_front();
        if (s != applied) {
            applied = s;
            transition = 2;
        }
    }
    CHECK(!ab.active());
    CHECK(t >= 4'000'000 && t < 4'200'000);
    auto r = ab.TakeResult();
    CHECK(!ab.TakeResult().has_value());
    return r;
}

void AbTests() {
    CHECK(JudgeAb(125, 160, 165) == AbVerdict::GpuLimited);
    CHECK(JudgeAb(125, 134, 165) == AbVerdict::PartlyGpuLimited);
    CHECK(JudgeAb(125, 127, 165) == AbVerdict::NotGpuLimited);
    CHECK(JudgeAb(164, 165, 165) == AbVerdict::AtCap);
    CHECK(JudgeAb(125, 127, 30) == AbVerdict::NotGpuLimited);  // stale target ignored
    CHECK(JudgeAb(150, 164, 165) == AbVerdict::GpuLimited);    // B reaches the cap: the gain is capped, not small
    CHECK(JudgeAb(158, 165, 165) == AbVerdict::GpuLimited);
    CHECK(JudgeAb(158, 158.5, 165) == AbVerdict::NotGpuLimited);
    CHECK(JudgeAb(0, 165, 165) == AbVerdict::Inconclusive);

    const auto r = SimulateAb(200'000);
    CHECK(r.has_value());
    if (r) {
        // the scale switches 2 frames late and the 2 frames after it take 50 ms: all inside the 200 ms settle time
        CHECK(std::fabs(r->nativeFps - 125.0) < 0.5);
        CHECK(std::fabs(r->testFps - 160.0) < 0.5);
        CHECK(r->verdict == AbVerdict::GpuLimited);
        CHECK(r->cycles == 2 && Near(r->testScale, 0.5f));
        CHECK(std::fabs(r->gainPct - 28.0) < 0.5);
    }
    const auto noSettle = SimulateAb(0);  // the same run without settle time is visibly skewed by the transitions
    CHECK(noSettle && noSettle->nativeFps < 120.0 && noSettle->testFps < 150.0);

    ScaleAB cancel(0.5f, 3, 1'000'000, 0);
    cancel.Start(0, 0);
    CHECK(cancel.OnFrame(10'000, 10'000) == 1.f);
    cancel.Cancel();
    CHECK(cancel.OnFrame(20'000, 10'000) == 0.f && !cancel.TakeResult().has_value());

    ScaleAB tooShort(0.5f, 1, 100'000, 90'000);  // barely any frame outside the settle time
    tooShort.Start(0, 0);
    for (int64_t now = 8000; tooShort.active(); now += 8000) tooShort.OnFrame(now, 8000);
    tooShort.Start(0, 0);  // a new test must not drop the result the log thread has not taken yet
    const auto s = tooShort.TakeResult();
    CHECK(s && s->verdict == AbVerdict::Inconclusive);
    tooShort.Cancel();
}

// ---------------- Phase 2: command-buffer nodes ----------------
std::vector<std::vector<uint8_t>>* g_fakeChunks = nullptr;
size_t g_growCalls = 0;
// Fake FUN_140425380: allocator {head, cursor, end}; new chunk of max(256, minBytes + 16) bytes.
void FakeGrow(void* alloc, size_t minBytes) {
    ++g_growCalls;
    auto** a = static_cast<uint8_t**>(alloc);
    const size_t size = std::max<size_t>(256, minBytes + 16);
    g_fakeChunks->emplace_back(size + 8);
    uint8_t* base = g_fakeChunks->back().data();
    a[0] = base;
    a[1] = base + 16;
    a[2] = base + size;
}
size_t g_nodeRuns = 0;
void CountNode(void*) { ++g_nodeRuns; }
void EngineNode(void*) {}

// A callee with float and stack arguments: the call probe must hand all of them over untouched.
__declspec(noinline) double ProbeTarget(int64_t a, double b, int64_t c, double d, int64_t e, double f, int64_t g) {
    return static_cast<double>(a) + b * 10 + static_cast<double>(c) * 100 + d * 1000 + static_cast<double>(e) * 1e4 +
           f * 1e5 + static_cast<double>(g) * 1e6;
}
uint32_t g_probeId = 0;
int g_probeHits = 0;
volatile double g_probeSink = 0;
void ProbeCallback(uint32_t id) {
    g_probeId = id;
    ++g_probeHits;
    g_probeSink = std::sin(g_probeSink + 1.0) * std::cos(2.0) + std::sqrt(3.0 + id);  // dirties xmm0-xmm2 at least
}

// Phase 7a: the CPU timeline splits wall time between consecutive stamps and tells sleeping from busy segments.
std::vector<int> g_caveOrder;

void SceneFake(void*) { g_caveOrder.push_back(1); }
void SceneAfter() { g_caveOrder.push_back(2); }

void CpuProfTests() {
    using namespace cpuprof;
    CHECK(!Calibrated() && CyclesToMs(12345) == 0.0);  // the first caller in the test run
    Calibrate();
    CHECK(Calibrated());
    const auto spinMs = [](double ms) {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        do QueryPerformanceCounter(&b);
        while (static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart < ms);
    };
    // 10 ms of spinning converts to about 10 ms (best of 3: a loaded machine preempts some runs)
    double busy = 0;
    for (int i = 0; i < 3; ++i) {
        const uint64_t c0 = ThreadCycles();
        spinMs(10);
        busy = std::max(busy, CyclesToMs(ThreadCycles() - c0));
    }
    CHECK(busy > 5.0 && busy < 20.0);
    Take();  // starts the window
    // stamps before the line's frame boundary are ignored (the owner is taken at the boundary)
    At(kRWaitStart);
    CHECK(LineOwner(kRender) == 0);
    for (int f = 0; f < 3; ++f) {
        At(kRSubmitEnd);  // boundary: between frames (sleeping) ...
        Sleep(20);
        At(kRSceneStart);  // ... record (busy)
        spinMs(10);
        At(kRSceneEnd);
    }
    At(kRSubmitEnd);
    CHECK(LineOwner(kRender) == GetCurrentThreadId());
    CHECK(LineOf(kMUpdateStart) == kMain && LineOf(kRReadbackStart) == kRender);
    static_assert(kStampCount == 17 && kRQueueWait == kRReadbackEnd + 1 && kRSubmitStart == kRQueueWait + 1);
    CHECK(LineOf(kRQueueWait) == kRender && LineOf(kRSubmitEnd) == kRender && LineOf(kMFrameStart) == kMain);
    At(kMUpdateStart);  // main line, not at its boundary: ignored
    CHECK(LineOwner(kMain) == 0);
    CountYield(kYieldAsset);
    CountYield(kYieldAsset);
    CHECK(YieldThread(kYieldAsset) == GetCurrentThreadId() && YieldThread(kYieldAddon) == 0);
    const Report r = Take();
    CHECK(r.seconds > 0.09 && r.seconds < 5.0);
    CHECK(r.frames[kRender] == 4 && r.frames[kMain] == 0 && r.main.empty());
    CHECK(std::fabs(r.yieldsPerSec[kYieldAsset] * r.seconds - 2.0) < 1e-6 && r.yieldsPerSec[kYieldReadback] == 0.0);
    double idleWall = 0, idleCpu = 0, recWall = 0, recCpu = 0;
    bool queueSeg = false;
    for (const auto& seg : r.render) {
        queueSeg = queueSeg || seg.name == "GPU queue wait";
        if (seg.name == "between frames") idleWall = seg.wallMs, idleCpu = seg.cpuMs;
        if (seg.name == "record scene") recWall = seg.wallMs, recCpu = seg.cpuMs;
    }
    // per frame over 4 boundaries: 3 x (>=20 ms asleep, ~10 ms busy) / 4
    CHECK(idleWall > 14.0 && recWall > 7.0);
    CHECK(queueSeg && r.render.size() == 12 && r.main.empty());  // every render segment is named
    CHECK(recCpu > 0.3 * recWall && recCpu <= 1.5 * recWall && recCpu > 5 * idleCpu);
    // another thread cannot stamp an owned line
    std::thread([] { At(kRSubmitEnd); }).join();
    CHECK(Take().frames[kRender] == 0);

    // the scene-end cave, run for real: harness = mov rax,rcx; jmp cave (the cave returns to the caller)
    NearPage page;
    CHECK(page.Init(reinterpret_cast<const uint8_t*>(&SceneFake), reinterpret_cast<const uint8_t*>(&SceneFake) + 1));
    const auto code = CallThenNotifyCave(0xC8, &SceneAfter);
    uint8_t* const cave = page.NextAddress();
    CHECK(code.size() == 27 && code[4] == 0xFF && code[5] == 0x90 && code[6] == 0xC8 && code.back() == 0xC3);
    if (page.AddCode(code) == cave) {
        uint8_t* const harness = page.NextAddress();
        std::vector<uint8_t> h = {0x48, 0x89, 0xC8, 0xE9, 0, 0, 0, 0};
        const int32_t disp = static_cast<int32_t>(cave - (harness + h.size()));
        std::memcpy(&h[4], &disp, 4);
        CHECK(page.AddCode(h) == harness);
        void* vtbl[0xC8 / 8 + 1] = {};
        vtbl[0xC8 / 8] = reinterpret_cast<void*>(&SceneFake);
        g_caveOrder.clear();
        reinterpret_cast<void (*)(void*)>(harness)(vtbl);
        CHECK(g_caveOrder == std::vector<int>({1, 2}));
    }
}

// Phase 7b: the GPU-timer wait sleeps only well before the expected end; the hook returns exactly when ready.
struct FakeQueryState {
    int64_t readyAtUs = 0;
    int polls = 0, flushes = 0, noFlushPolls = 0;
    bool onlyFlushCompletes = false;      // a driver whose DONOTFLUSH polls never see completion
    std::atomic<HRESULT> failHr{S_OK};    // a removed device (set from another thread in one test)
    void Clear() {
        readyAtUs = 0;
        polls = flushes = noFlushPolls = 0;
        onlyFlushCompletes = false;
        failHr = S_OK;
    }
};
FakeQueryState g_fq;
int64_t QpcUs() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return c.QuadPart / f.QuadPart * 1'000'000 + c.QuadPart % f.QuadPart * 1'000'000 / f.QuadPart;
}
HRESULT STDMETHODCALLTYPE FakeGetData(void*, void*, void* data, UINT size, UINT flags) {
    ++g_fq.polls;
    const bool noFlush = (flags & 1) != 0;  // D3D11_ASYNC_GETDATA_DONOTFLUSH
    if (noFlush) ++g_fq.noFlushPolls; else ++g_fq.flushes;
    if (g_fq.failHr != S_OK) return g_fq.failHr;
    if (QpcUs() < g_fq.readyAtUs || (noFlush && g_fq.onlyFlushCompletes)) return S_FALSE;
    std::memset(data, 0x5A, size);
    return S_OK;
}
bool FakeOrigPoll(void*, void** q, void* data, uint32_t size) {  // the game's: flags 0
    return FakeGetData(nullptr, *q, data, size, 0) == S_OK;
}
int g_fakeYields = 0;
int FakeYield(uint32_t) { return ++g_fakeYields, 0; }

void CpuSaveTests() {
    using namespace cpusave;
    const int64_t T = 100'000'000;  // a clock origin for the pure tests
    {
        WaitPlanner w;
        w.Reset(T);
        CHECK(w.ExpectUs(T) == 0 && w.SleepUs(0, T) == 0);  // nothing learnt: no sleep
        for (int i = 0; i < 3; ++i) w.WaitDone(3000, T + i * 7000);
        CHECK(w.ExpectUs(T + 21000) == 0);                  // fewer than 4 frames
        w.WaitDone(3200, T + 21000);
        CHECK(w.ExpectUs(T + 21000) == 3000);               // shortest recent frame wait
        CHECK(w.MarginUs(T) == 775);                        // 500 x 1.25 + 150 (start guess)
        CHECK(w.MarginUs(T + 500'000) == 462);              // halves every 0.5 s: 250 x 1.25 + 150
        const int64_t m = w.MarginUs(T + 21000);
        CHECK(w.SleepUs(0, T + 21000) == 3000 - m);
        CHECK(w.SleepUs(3000 - m - 199, T + 21000) == 0);  // under 200 us left: poll instead
        // a zero (result already there) in the recent frames: no sleeping
        w.WaitDone(0, T + 28000);
        CHECK(w.ExpectUs(T + 28000) == 0 && w.SleepUs(0, T + 28000) == 0);
        // old frames are forgotten: after 250 ms only fresh waits count
        for (int i = 0; i < 4; ++i) w.WaitDone(2000, T + 400'000 + i * 7000);
        CHECK(w.ExpectUs(T + 421'000) == 2000);
        CHECK(w.ExpectUs(T + 900'000) == 0);  // all stale
        // a huge timer lateness is capped at 1 ms and decays with time, even without sleeps
        w.Slept(1000, 9000, T + 421'000);
        CHECK(w.MarginUs(T + 421'000) == 1400);  // 1000 x 1.25 + 150
        CHECK(w.MarginUs(T + 421'000 + 2'000'000) < 250);
        // a wait far longer than 4 ms: capped sleeps, polls in between
        for (int i = 0; i < 16; ++i) w.WaitDone(100000, T + 3'000'000 + i);
        CHECK(w.SleepUs(0, T + 3'000'016) == WaitPlanner::kMaxSleepUs);
    }
    {
        YieldThrottle y;
        bool early = false;
        int64_t t = 1000;
        for (; t < 2000; t += 5) {  // empty passes: yield returns, next call 5 us later
            early |= y.ShouldSleep(t);
            y.Done(t + 1);
        }
        CHECK(!early);
        CHECK(y.ShouldSleep(t));  // 1 ms of empty passes
        y.Done(t + 100);          // slept
        CHECK(y.ShouldSleep(t + 105));
        y.Done(t + 106);
        CHECK(!y.ShouldSleep(t + 150));  // a 44 us pass did work: the streak ends
    }

    // the hook, against a fake context whose GetData becomes ready at a set time
    struct FakeCtx {
        void** vt;
    };
    static void* vt[64] = {};
    vt[29] = reinterpret_cast<void*>(&FakeGetData);  // ID3D11DeviceContext::GetData
    static FakeCtx ctx{vt};
    static void* ctxSlot = &ctx;
    static void* noCtx = nullptr;
    void* query = reinterpret_cast<void*>(0x1234);
    void* noQuery = nullptr;
    uint64_t data[2] = {};
    // one frame's readback, as FUN_140455CD0 does it: disjoint (16 bytes, ready), then two timestamps
    const auto frame = [&](int64_t readyInUs) {
        const int64_t t0 = QpcUs();
        g_fq.readyAtUs = 0;
        bool ok = HookPoll(nullptr, &query, data, 16);
        g_fq.readyAtUs = t0 + readyInUs;
        ok = ok && HookPoll(nullptr, &query, data, 8) && HookPoll(nullptr, &query, data, 8);
        return ok ? QpcUs() - t0 : -1;
    };
    InitGpuWait(&FakeOrigPoll, &ctxSlot);
    SetEnabled(false, false);
    g_fq.Clear();
    CHECK(HookPoll(nullptr, &query, data, 16) && g_fq.flushes == 1 && g_fq.noFlushPolls == 0);  // off: the game's
    SetEnabled(true, false);
    g_fq.Clear();
    CHECK(HookPoll(nullptr, &query, data, 16) && g_fq.flushes == 0 && g_fq.noFlushPolls == 1 &&
          data[1] == 0x5A5A5A5A5A5A5A5Aull);
    Take();
    int64_t worstOver = 0;
    for (int i = 0; i < 8; ++i) {  // frames waiting ~3 ms: after 4, most of the wait is asleep, none ends late
        g_fq.Clear();
        const int64_t took = frame(3000);
        CHECK(took >= 3000);
        worstOver = std::max(worstOver, took - 3000);
    }
    Stats st = Take();
    CHECK(st.gpuWaitOn && st.waits == 8 && st.sleeps >= 2 && st.sleptMs > 2.0 && st.reflushHits == 0);
    CHECK(worstOver < 20000);  // generous: a loaded test machine
    // the waits get shorter (3 ms -> 1 ms, no zero frame): the oversleep shrinks fast
    {
        int64_t over = 0;
        for (int i = 0; i < 6; ++i) {
            g_fq.Clear();
            const int64_t took = frame(1000);
            if (i >= 3) over = std::max(over, took - 1000);
        }
        CHECK(over < 900);  // learning the middle of the sleep halves the oversleep every frame
    }
    Take();
    // a frame whose result is already there turns sleeping off (zeros count)
    g_fq.Clear();
    CHECK(frame(0) >= 0);
    g_fq.Clear();
    CHECK(frame(1500) >= 1500);
    st = Take();
    CHECK(st.sleeps == 0);
    // DONOTFLUSH never sees completion: the safety re-flush finds it about 2 ms later
    g_fq.Clear();
    g_fq.onlyFlushCompletes = true;
    {
        const int64_t t0 = QpcUs();
        CHECK(HookPoll(nullptr, &query, data, 8));
        CHECK(QpcUs() - t0 >= 2000);
    }
    st = Take();
    CHECK(st.reflushes >= 1 && st.reflushHits == 1);
    // a removed device: the game's call (one flushing poll), no hang
    g_fq.Clear();
    g_fq.failHr = DXGI_ERROR_DEVICE_REMOVED;
    CHECK(!HookPoll(nullptr, &query, data, 8) && g_fq.flushes == 1 && g_fq.noFlushPolls == 1);
    // ... also when it fails in the middle of a wait
    g_fq.Clear();
    g_fq.readyAtUs = QpcUs() + 1'000'000;
    {
        std::thread fail([&] {
            Sleep(5);
            g_fq.failHr = DXGI_ERROR_DEVICE_REMOVED;
        });
        CHECK(!HookPoll(nullptr, &query, data, 8));
        fail.join();
    }
    // no context or no query: the game's call
    g_fq.Clear();
    InitGpuWait(&FakeOrigPoll, &noCtx);
    CHECK(HookPoll(nullptr, &query, data, 8) && g_fq.flushes == 1 && g_fq.noFlushPolls == 0);
    InitGpuWait(&FakeOrigPoll, &ctxSlot);
    g_fq.Clear();
    CHECK(HookPoll(nullptr, &noQuery, data, 8) && g_fq.flushes == 1 && g_fq.noFlushPolls == 0);
    SetEnabled(false, false);

    // Asset Manager hook: off = the game's yield; on = sleeps after 1 ms of empty passes
    InitAssetYield(&FakeYield);
    g_fakeYields = 0;
    Take();
    CHECK(HookAssetYield(0) == 0 && g_fakeYields == 1);
    SetEnabled(false, true);
    const int64_t a0 = QpcUs();
    uint64_t sleeps = 0, calls = 0;
    while (QpcUs() - a0 < 200'000 && !sleeps) {  // until the first sleep (a preemption only delays it)
        HookAssetYield(0);
        const Stats part = Take();
        sleeps += part.assetSleeps;
        calls += part.assetYields;
    }
    CHECK(sleeps >= 1 && calls > sleeps);
    CHECK(HookAssetYield(5) == 0);  // another mode: always the game's
    SetEnabled(false, false);
    InitAssetYield(nullptr);
    InitGpuWait(nullptr, nullptr);
}

// 0.10.0 GPU queue: the gate's index rules, the pacer's choices and wait, the measurement's arithmetic, and a frame
// simulation of the engine's readback ring under each mode (with live switches and the fault path).
struct FakeWait {
    int64_t t = 0, readyAt = 0, lateUs = 0;
    bool onlyFlush = false, fail = false;
    int polls = 0, flushes = 0, pauses = 0, sleeps = 0;
};
int FakeWaitPoll(void* u, bool flush) {
    auto* f = static_cast<FakeWait*>(u);
    ++f->polls;
    f->flushes += flush ? 1 : 0;
    f->t += 2;  // a poll costs 2 us
    if (f->fail) return -1;
    return f->t >= f->readyAt && (flush || !f->onlyFlush) ? 1 : 0;
}
int64_t FakeWaitNow(void* u) { return static_cast<FakeWait*>(u)->t; }
void FakeWaitSleep(void* u, int64_t us) {
    auto* f = static_cast<FakeWait*>(u);
    f->t += us + f->lateUs;
    ++f->sleeps;
}
void FakeWaitPause(void* u) {
    auto* f = static_cast<FakeWait*>(u);
    f->t += 10;
    ++f->pauses;
}

// The engine's Present task around the readback, per frame, against a GPU model (times in us). `legacy` = the gate
// passes the engine's call through (0.9.0: it reads lag 1 and waits for that slot); otherwise the gate keeps its lag
// and the pacer waits per mode before the submit.
struct QueueSeg {
    gpuqueue::Mode mode = gpuqueue::Mode::Off;
    bool legacy = false;
    int frames = 400;
    int latency = 1;  // mode 2's MaxFrameLatency
};
struct QueueOut {
    double periodUs = 0, engineWaits = 0, pacerWaits = 0, gapUs = 0, lagAvg = 0, readsPerCall = 0;
    int lagMin = 99, lagMax = 0;
    int notReadyReads = 0;   // engaged gate let the engine read a slot that was not done
    int ringFullOutside = 0; // W == R at a readback that did not directly follow a burst of skipped readbacks
};
std::vector<QueueOut> RunQueueSim(const std::vector<QueueSeg>& segs, double skipChance, int burstEvery,
                                  uint32_t seed) {
    using namespace gpuqueue;
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> gpuJitter(0, 1000);
    std::uniform_real_distribution<double> coin(0.0, 1.0);
    constexpr int64_t kCpuUs = 3000, kRhiUs = 2000, kSubmitLatencyUs = 400, kTailUs = 600, kGpuUs = 6000;
    std::vector<int64_t> done, submitAt;
    int slotList[16];
    for (int& s : slotList) s = -1;
    uint32_t W = 0, R = 0;
    int64_t t = 0, gpuFree = 0;
    bool engaged = false, restore = false, prevSkipped = false;
    std::vector<QueueOut> outs;
    int k = 0;
    for (const QueueSeg& seg : segs) {
        if (!seg.legacy) engaged = true;
        if (seg.legacy && engaged) restore = true, engaged = false;  // the fault path
        QueueOut o;
        int64_t periodFrom = 0;
        int measured = 0, calls = 0, reads = 0;
        int64_t lagSum = 0, engineWaits = 0, pacerWaits = 0, gapSum = 0;
        for (int f = 0; f < seg.frames; ++f, ++k) {
            const bool warm = f >= 30;
            if (warm && !periodFrom) periodFrom = t;
            t += kCpuUs;                                                          // record the scene
            if (k > 0) t = std::max(t, submitAt[k - 1] + kRhiUs);                // wait for the RHI Thread
            slotList[W] = k;                                                      // End(slot W) into this list
            W = (W + 1) & kRingMask;
            const int dxgi = engaged && seg.mode == Mode::NoWait ? seg.latency : 3;  // Present's frame latency
            if (k - 1 - dxgi >= 0) t = std::max(t, done[k - 1 - dxgi]);
            const bool burst = burstEvery && k % burstEvery >= burstEvery - 20;
            const bool skip = burst || coin(rng) < skipChance;                   // the skip byte: no readback
            if (!skip) {
                if (W == R) {  // ring full: the engine spins on slot R before the gate
                    if (!prevSkipped) ++o.ringFullOutside;
                    t = std::max(t, done[slotList[R]]);
                }
                ++calls;
                if (!engaged) {
                    if (restore) {
                        R = ReadIndexForGameLag(W, R);
                        restore = false;
                    }
                    const int lag = LagOf(W, R);
                    lagSum += lag;
                    if (warm) o.lagMin = std::min(o.lagMin, lag), o.lagMax = std::max(o.lagMax, lag);
                    if (lag >= 1) {  // AMD: the disjoint is done early; FUN_140455CD0 then waits for the slot
                        if (done[slotList[R]] > t) ++engineWaits, t = done[slotList[R]];
                        R = (R + 1) & kRingMask, ++reads;
                    }
                } else {
                    const int tl = TargetLag(seg.mode, seg.latency);
                    R = ReadIndexAfterDrop(W, R, tl, tl + 1);
                    const int lag = LagOf(W, R);
                    lagSum += lag;
                    if (warm) o.lagMin = std::min(o.lagMin, lag), o.lagMax = std::max(o.lagMax, lag);
                    const bool ready = lag >= 1 && slotList[R] >= 0 && done[slotList[R]] <= t;
                    if (ShouldRead(lag, ready)) {
                        if (done[slotList[R]] > t) ++o.notReadyReads;
                        R = (R + 1) & kRingMask, ++reads;
                    }
                }
            }
            prevSkipped = skip;
            if (engaged && k > 0) {  // the pacer
                const Target tg = ChooseTarget(seg.mode, true, true, true);
                const int64_t until = tg == Target::Marker ? done[k - 1] - kTailUs
                                      : tg == Target::ListEnd ? done[k - 1] : 0;
                if (until > t) ++pacerWaits, t = until;
            }
            submitAt.push_back(t);
            const int64_t start = std::max(t + kSubmitLatencyUs, gpuFree);
            if (warm && k > 0) gapSum += start - gpuFree, ++measured;
            done.push_back(start + kGpuUs + gpuJitter(rng));
            gpuFree = done.back();
        }
        const double n = measured ? measured : 1;
        o.periodUs = static_cast<double>(t - periodFrom) / n;
        o.engineWaits = engineWaits / static_cast<double>(seg.frames);
        o.pacerWaits = pacerWaits / static_cast<double>(seg.frames);
        o.gapUs = gapSum / n;
        o.lagAvg = calls ? static_cast<double>(lagSum) / calls : 0;
        o.readsPerCall = calls ? static_cast<double>(reads) / calls : 0;
        outs.push_back(o);
    }
    return outs;
}

void GpuQueueTests() {
    using namespace gpuqueue;
    // read lag (W already advanced past this frame's slot)
    CHECK(LagOf(1, 0) == 0 && LagOf(2, 0) == 1 && LagOf(3, 1) == 1 && LagOf(3, 0) == 2);
    CHECK(LagOf(0, 15) == 0 && LagOf(0, 14) == 1 && LagOf(5, 5) == 15 && LagOf(0, 0) == 15);
    // the catch-up: target 2, at most 3
    for (uint32_t r : {7u, 8u, 6u}) CHECK(ReadIndexAfterDrop(10, r, 2, 3) == r);  // lags 2, 1, 3
    CHECK(ReadIndexAfterDrop(10, 5, 2, 3) == 7 && LagOf(10, 7) == 2);              // lag 4 -> 2
    CHECK(ReadIndexAfterDrop(3, 3, 2, 3) == 0 && LagOf(3, 0) == 2);                // ring full -> 2
    CHECK(ReadIndexAfterDrop(1, 11, 2, 3) == 14 && LagOf(1, 14) == 2);             // wraparound (lag 5)
    // back to the game's lag 1 (fault path); lag 0 and 1 stay
    CHECK(ReadIndexForGameLag(10, 7) == 8 && LagOf(10, 8) == 1);
    CHECK(ReadIndexForGameLag(10, 8) == 8 && ReadIndexForGameLag(10, 9) == 9 && ReadIndexForGameLag(3, 3) == 1);
    CHECK(!ShouldRead(0, true) && !ShouldRead(0, false) && ShouldRead(1, true) && !ShouldRead(2, false) &&
          ShouldRead(5, true));
    CHECK(TargetLag(Mode::EarlyRelease, 3) == 2 && TargetLag(Mode::Off, 1) == 2);
    CHECK(TargetLag(Mode::NoWait, 1) == 2 && TargetLag(Mode::NoWait, 2) == 3 && TargetLag(Mode::NoWait, 3) == 4);
    CHECK(TargetLag(Mode::NoWait, 0) == 2 && TargetLag(Mode::NoWait, 9) == 4);
    CHECK(Effective(1, true, true) == Mode::Off && Effective(0, false, true) == Mode::Off);
    CHECK(Effective(1, false, false) == Mode::EarlyRelease && Effective(2, false, true) == Mode::NoWait);
    CHECK(Effective(2, false, false) == Mode::EarlyRelease && Effective(7, false, true) == Mode::NoWait);
    // the pacer's target
    for (bool a : {false, true})
        for (bool b : {false, true}) CHECK(ChooseTarget(Mode::NoWait, a, b, true) == Target::None);
    CHECK(ChooseTarget(Mode::Off, true, true, true) == Target::ListEnd);
    CHECK(ChooseTarget(Mode::Off, true, true, false) == Target::None);
    CHECK(ChooseTarget(Mode::EarlyRelease, true, true, true) == Target::Marker);
    CHECK(ChooseTarget(Mode::EarlyRelease, true, true, false) == Target::Marker);
    CHECK(ChooseTarget(Mode::EarlyRelease, false, true, true) == Target::ListEnd);   // no marker in that list
    CHECK(ChooseTarget(Mode::EarlyRelease, true, false, true) == Target::ListEnd);   // too much work after it
    CHECK(ChooseTarget(Mode::EarlyRelease, false, false, false) == Target::None);
    // marker generations: only the previous list's counts. A list submitted around the hook (the engine's early
    // submit) does not advance the generation: its marker carries the current one and is not used.
    CHECK(!MarkerIsPrevious(0, ~0ull) && !MarkerIsPrevious(0, 0) && MarkerIsPrevious(1, 0));
    CHECK(MarkerIsPrevious(42, 41) && !MarkerIsPrevious(42, 42) && !MarkerIsPrevious(42, 40) &&
          !MarkerIsPrevious(42, ~0ull));
    // the gap's arithmetic
    CHECK(GapMs(1000, 1600, 1'000'000, false) && Near(*GapMs(1000, 1600, 1'000'000, false), 0.6));
    CHECK(!GapMs(1000, 1600, 1'000'000, true) && !GapMs(1000, 1600, 0, false) && !GapMs(1600, 1000, 1'000'000, false));
    CHECK(!GapMs(0, 2'000'000, 1'000'000, false) && GapMs(0, 1'000'000, 1'000'000, false));  // > 1 s: unusable
    CHECK(!GapMs(~0ull - 10, 5, 1'000'000, false));                                          // no 64-bit wrap
    {
        MsHistogram h;
        CHECK(h.Count() == 0 && h.Avg() == 0 && h.Percentile(0.5) == 0);
        for (int i = 0; i < 1000; ++i) h.Add(i / 1000.0);  // uniform 0..1 ms
        CHECK(h.Count() == 1000 && Near(h.Avg(), 0.4995, 1e-9) && Near(h.Max(), 0.999));
        CHECK(std::fabs(h.Percentile(0.95) - 0.95) <= MsHistogram::kBinMs);
        CHECK(std::fabs(h.Percentile(0.5) - 0.5) <= MsHistogram::kBinMs);
        h.Add(80.0);  // above the bins: counted in the average and the maximum
        h.Add(-1.0);  // ignored
        CHECK(h.Count() == 1001 && h.Max() == 80.0 && Near(h.Avg(), (499.5 + 80.0) / 1001, 1e-9));
        CHECK(h.Percentile(1.0) == 80.0 && h.Percentile(0.95) < 1.0);
        h.Clear();
        CHECK(h.Count() == 0 && h.Max() == 0 && h.Percentile(0.95) == 0);
    }
    {  // the runway after the marker: the worst of the recent frames, known after 4
        RunwayCheck rc;
        const int64_t T = 50'000'000;
        CHECK(rc.WorstMs(T) == -1);
        rc.Add(0.3, T);
        rc.Add(0.5, T + 7000);
        rc.Add(0.2, T + 14000);
        CHECK(rc.WorstMs(T + 14000) == -1);
        rc.Add(0.4, T + 21000);
        CHECK(Near(rc.WorstMs(T + 21000), 0.5));
        CHECK(rc.WorstMs(T + 600'000) == -1);  // stale
        for (int i = 0; i < 16; ++i) rc.Add(4.0, T + 700'000 + i);  // a heavy UI: the old ones are overwritten
        CHECK(Near(rc.WorstMs(T + 700'016), 4.0));
        rc.Clear();
        CHECK(rc.WorstMs(T + 700'016) == -1);
    }
    {  // frame latency: set once per change, the original back when leaving mode 2
        LatencyControl lc;
        auto a = lc.Update(0, 3);
        CHECK(!a.set);  // nothing applied: nothing to restore
        a = lc.Update(1, 3);
        CHECK(a.set && a.value == 1);
        CHECK(!lc.Update(1, 3).set);
        a = lc.Update(2, 3);
        CHECK(a.set && a.value == 2);
        a = lc.Update(0, 3);
        CHECK(a.set && a.value == 3);
        CHECK(!lc.Update(0, 3).set);
    }
    // the pacer's wait, on a fake clock
    const auto io = [](FakeWait& f) { return WaitIo{&f, &FakeWaitPoll, &FakeWaitNow, &FakeWaitSleep, &FakeWaitPause}; };
    const int64_t T0 = 10'000'000;
    {
        FakeWait f;
        f.t = T0;
        f.readyAt = 0;
        cpusave::WaitPlanner pl;
        pl.Reset(T0);
        const WaitResult r = QuietWait(io(f), &pl, 100'000);
        CHECK(r.ready && r.waitedUs == 0 && r.readyAtUs == 0 && f.polls == 1 && f.flushes == 0 && f.sleeps == 0);
    }
    {  // a planner that expects 3 ms: one sleep, found right after it -> ready at the middle of the sleep
        FakeWait f;
        f.t = T0;
        cpusave::WaitPlanner pl;
        pl.Reset(T0);
        for (int i = 0; i < 4; ++i) pl.WaitDone(3000, T0 - 1000 + i);
        const int64_t margin = pl.MarginUs(T0);
        f.readyAt = T0 + 2000;
        const WaitResult r = QuietWait(io(f), &pl, 100'000);
        const int64_t slept = 3000 - margin;  // asked at the wait's start (the first poll's 2 us count as asleep)
        CHECK(r.ready && r.sleeps == 1 && f.sleeps == 1 && r.sleptUs == slept + 2 && f.flushes == 0);
        CHECK(r.readyAtUs == (slept + 2) / 2 && r.waitedUs == slept + 4);
    }
    {  // without a planner: the game's way (flushing polls, pauses, no sleep)
        FakeWait f;
        f.t = T0;
        f.readyAt = T0 + 1000;
        const WaitResult r = QuietWait(io(f), nullptr, 100'000);
        CHECK(r.ready && r.sleeps == 0 && f.sleeps == 0 && f.pauses > 50 && f.flushes == f.polls);
        CHECK(r.waitedUs >= 1000 && r.waitedUs < 1020 && r.readyAtUs == r.waitedUs);
    }
    {  // DONOTFLUSH never sees it: one flushing poll per 2 ms awake finds it
        FakeWait f;
        f.t = T0;
        f.onlyFlush = true;
        cpusave::WaitPlanner pl;
        pl.Reset(T0);  // nothing learnt: awake polling
        const WaitResult r = QuietWait(io(f), &pl, 100'000);
        CHECK(r.ready && r.reflushes == 1 && f.flushes == 1 && r.waitedUs >= kReflushUs && r.waitedUs < kReflushUs + 20);
        CHECK(r.readyAtUs == r.waitedUs && r.sleeps == 0);
    }
    {  // a failure ends the wait at once
        FakeWait f;
        f.t = T0;
        f.fail = true;
        cpusave::WaitPlanner pl;
        pl.Reset(T0);
        const WaitResult r = QuietWait(io(f), &pl, 100'000);
        CHECK(r.failed && !r.ready && !r.timedOut && f.polls == 1);
    }
    {  // never ready: gives up after the timeout, sleeping no further than it
        FakeWait f;
        f.t = T0;
        f.readyAt = T0 + 10'000'000;
        f.lateUs = 50;
        cpusave::WaitPlanner pl;
        pl.Reset(T0);
        for (int i = 0; i < 16; ++i) pl.WaitDone(100'000, T0 - 1000 + i);
        const WaitResult r = QuietWait(io(f), &pl, 100'000);
        CHECK(r.timedOut && !r.ready && !r.failed && r.waitedUs >= 100'000 && r.waitedUs < 100'000 + 200);
        FakeWait g;
        g.t = T0;
        g.readyAt = T0 + 10'000'000;
        const WaitResult s = QuietWait(io(g), nullptr, 5000);
        CHECK(s.timedOut && s.waitedUs >= 5000 && s.waitedUs < 5020);
    }

    // The frames: GPU-bound (6-7 ms per list, 3 ms of CPU). 0.9.0 first, then the modes with live switches, then the
    // fault path (the gate passes the engine's call through again, R moved back to lag 1).
    {
        const std::vector<QueueSeg> segs = {
            {Mode::Off, true}, {Mode::EarlyRelease}, {Mode::Off}, {Mode::EarlyRelease}, {Mode::NoWait, false, 400, 1},
            {Mode::NoWait, false, 400, 3}, {Mode::Off}, {Mode::Off, true}};
        const auto o = RunQueueSim(segs, 0.0, 0, 7);
        CHECK(o.size() == segs.size());
        if (o.size() == segs.size()) {
            const QueueOut &legacy = o[0], &early = o[1], &off = o[2], &early2 = o[3], &nw1 = o[4], &nw3 = o[5],
                           &off2 = o[6], &fault = o[7];
            // 0.9.0: the engine waits for the frame just presented, every frame, at lag 1
            CHECK(legacy.lagMin == 1 && legacy.lagMax == 1 && legacy.engineWaits > 0.95 && legacy.pacerWaits == 0);
            CHECK(legacy.gapUs > 350 && legacy.gapUs < 450);  // the submit latency, every frame
            // OFF with the gate: the same pacing (the pacer waits instead of the engine), at lag 2
            // (after mode 2 a lag of 3 may stay: within the target + 1, a done slot is read every frame)
            CHECK(off.lagMin == 2 && off.lagMax == 2 && off2.lagMin == off2.lagMax && off2.lagMin >= 2 && off2.lagMax <= 3);
            for (const QueueOut* x : {&off, &off2}) {
                CHECK(x->engineWaits == 0 && x->notReadyReads == 0);
                CHECK(std::fabs(x->pacerWaits - legacy.engineWaits) < 0.05);
                CHECK(std::fabs(x->periodUs - legacy.periodUs) < 0.02 * legacy.periodUs);
                CHECK(std::fabs(x->gapUs - legacy.gapUs) < 30 && x->readsPerCall > 0.99);
            }
            // mode 1: released 0.6 ms early, the 0.4 ms submit latency disappears
            for (const QueueOut* x : {&early, &early2}) {
                CHECK(x->lagMin == 2 && x->lagMax == 2 && x->engineWaits == 0 && x->notReadyReads == 0);
                CHECK(x->pacerWaits > 0.95 && x->gapUs < 10 && x->periodUs < legacy.periodUs - 300);
                CHECK(x->readsPerCall > 0.99);
            }
            // mode 2: no pacer wait; the lag follows the frame latency, never above target + 1
            CHECK(nw1.pacerWaits == 0 && nw1.engineWaits == 0 && nw1.notReadyReads == 0 && nw1.gapUs < 10);
            CHECK(nw1.lagMin >= 1 && nw1.lagMax <= 3 && nw3.lagMin >= 1 && nw3.lagMax <= 5 && nw3.notReadyReads == 0);
            // the fault path: lag 1 again from its first frame, the engine's own wait is back
            CHECK(fault.lagMin == 1 && fault.lagMax == 1 && fault.engineWaits > 0.95 && fault.pacerWaits == 0);
            CHECK(std::fabs(fault.periodUs - legacy.periodUs) < 0.02 * legacy.periodUs);
            for (const QueueOut& x : o) CHECK(x.ringFullOutside == 0);
        }
    }
    // Frames without a readback (the engine's skip byte): 1% at random plus a burst of 20 every 500 frames. The lag
    // stays within target + 1 (older slots are dropped), every read slot is done, the ring fills only in a burst.
    for (const Mode m : {Mode::EarlyRelease, Mode::Off, Mode::NoWait}) {
        for (const int lat : {1, 2, 3}) {
            if (m != Mode::NoWait && lat > 1) continue;
            const auto o = RunQueueSim({{m, false, 6000, lat}}, 0.01, 500, 11u + static_cast<uint32_t>(lat));
            CHECK(o.size() == 1);
            if (o.size() != 1) continue;
            const int tl = TargetLag(m, lat);
            CHECK(o[0].notReadyReads == 0 && o[0].engineWaits == 0 && o[0].ringFullOutside == 0);
            CHECK(o[0].lagMin >= 1 && o[0].lagMax <= tl + 1);
            CHECK(o[0].readsPerCall > 0.95);
        }
    }
}

void ExperimentAbTests() {
    // variants: none set -> built-in list (4) + all together; game values first
    const auto def = BuildExperimentVariants(LiveSettings{});
    CHECK(def.size() == 6 && def[0].name == "game values" && def[0].exp == LiveSettings{});
    CHECK(def[1].name == "ShadowDistance=150" && def[1].exp.shadowDistance == 150.f && def[1].exp.ssr);
    CHECK(def[3].name == "SSR=0" && !def[3].exp.ssr && def[3].exp.shadowDistance == 0.f);
    CHECK(def[4].name == "LodScale=1.25" && def[4].exp.lodScale == 1.25f && def[4].exp.ssr);
    // AO stays on in the built-in list (switching it off visibly flattens the image)
    CHECK(def[5].name == "all together" && def[5].exp.ao && !def[5].exp.ssr && def[5].exp.lodScale == 1.25f &&
          def[5].exp.smallObjectCull == 0.f);
    LiveSettings one;
    one.dof = false;
    one.mipBias = false;  // not an experiment: not copied
    // unavailable switches are dropped from the wanted set (built-in list included)
    const auto noLod = BuildExperimentVariants(LiveSettings{}, [](LiveSettings& l) { l.lodScale = 0.f; });
    CHECK(noLod.size() == 5 && noLod[4].name == "all together" && noLod[4].exp.lodScale == 0.f);
    const auto single = BuildExperimentVariants(one);
    CHECK(single.size() == 2 && single[1].name == "DoF=0" && single[1].exp.mipBias);
    CHECK(DescribeExperiments(LiveSettings{}) == "none");
    LiveSettings dst;
    dst.mipBias = false;
    CopyExperiments(dst, single[1].exp);
    CHECK(!dst.dof && !dst.mipBias);

    // schedule: A V1 A V2 per cycle; 1 s settle of 3 s windows; result after a drain of one settle period
    ExperimentAB ab(2, 3'000'000, 1'000'000);
    std::vector<ExpVariant> v = {{"game values", {}}, {"x", {}}, {"y", {}}};
    ab.Start(v, 0);
    CHECK(ab.active() && ab.windows() == 9 && ab.TotalUs() == 27'000'000 && ab.VariantOfWindow(8) == 0);
    CHECK(ab.VariantOfWindow(0) == 0 && ab.VariantOfWindow(1) == 1 && ab.VariantOfWindow(3) == 2 &&
          ab.VariantOfWindow(5) == 1 && ab.VariantOfWindow(6) == 0);
    int64_t now = 0;
    bool sawSettle = false, variantRight = true, sawFinished = false;
    int lastTag = -1, tags = 0, variant = 0;
    std::optional<ExperimentAB::Finished> fin;
    for (int i = 0; i < 4000 && !fin; ++i) {
        const int64_t frame = variant > 0 ? 8000 : 10000;  // variant windows run faster (8 ms vs 10 ms)
        now += frame;
        const auto st = ab.OnFrame(now, frame, 0.67f);
        variant = st.variant;
        if (st.finished) sawFinished = ab.busy() && ab.windowsOfResult() == 9;
        if (ab.active() && st.tag < 0) sawSettle = true;
        if (st.tag >= 0) {
            variantRight = variantRight && st.variant == ab.VariantOfWindow(st.tag) && st.tag >= lastTag;
            if (st.tag != lastTag) ++tags;
            lastTag = st.tag;
        }
        fin = ab.TakeFinished();
    }
    const bool sawTag = tags == 9;
    CHECK(fin && !ab.active() && !ab.busy() && sawSettle && sawTag && variantRight && sawFinished);
    if (fin) {
        CHECK(fin->frames.size() == 9 && fin->frames[0] > 150 && fin->frames[0] < 210 && fin->frames[8] > 150);
        CHECK(fin->minScale == 0.67f && fin->maxScale == 0.67f);
        // GPU: label 2 costs 1.0 ms in A windows and 0.4 in variant "x" windows
        std::vector<ExpWindowGpu> gpu(9);
        for (int w = 0; w < 9; ++w) {
            gpu[w].frames = 100;
            gpu[w].labelMs = {0.0, 0.5, fin->frames.size() && w % 2 && (w / 2) % 2 == 0 ? 0.4 : 1.0};
            gpu[w].totalMs = gpu[w].labelMs[1] + gpu[w].labelMs[2];
        }
        auto noGpu = *fin;
        fin->gpu = gpu;
        const auto lines = SummarizeExperimentAB(*fin, {"a", "b", "c"});
        CHECK(lines.size() == 2 && lines[0].name == "x" && lines[1].name == "y");
        if (lines.size() == 2) {
            CHECK(Near(lines[0].baseFps, 100.0, 2.0) && Near(lines[0].fps, 125.0, 3.0) &&
                  Near(lines[0].gainPct, 25.0, 3.0));
            CHECK(lines[0].gpu && Near(lines[0].baseGpuMs, 1.5, 1e-9) && Near(lines[0].gpuDeltaMs, -0.6, 1e-9));
            CHECK(lines[0].changes.size() == 1 && lines[0].changes[0].first == "c" &&
                  Near(lines[0].changes[0].second, -0.6, 1e-9));
            CHECK(lines[1].gpu && Near(lines[1].gpuDeltaMs, 0.0, 1e-9) && lines[1].changes.empty());
        }
        CHECK(SummarizeExperimentAB(noGpu, {}).size() == 2);  // no GPU data: FPS only
        CHECK(!SummarizeExperimentAB(noGpu, {})[0].gpu);
        // a linear drift of the scene cancels out: windows' FPS 100, 102, 104, ... and no real effect
        auto drift = noGpu;
        for (size_t w = 0; w < drift.frames.size(); ++w) {
            drift.frames[w] = 100 + 2 * w;
            drift.us[w] = 1'000'000;
        }
        for (const auto& l : SummarizeExperimentAB(drift, {})) CHECK(Near(l.gainPct, 0.0, 1e-9) || Near(l.fps, l.baseFps, 1e-9));
    }
    ab.Start(v, 0);
    ab.Cancel();
    const auto idle = ab.OnFrame(5'000'000, 10000);
    CHECK(!ab.active() && idle.tag == -1 && idle.variant == -1);
    ExperimentAB none(2, 3'000'000, 1'000'000);
    none.Start({{"game values", {}}}, 0);  // nothing to compare
    CHECK(!none.active() && none.windows() == 0);

    // 0.11.0: DirectDraw / FullPrepass / StateSort are [Experiments] switches (experiment A/B variants, off/on key);
    // GeometryStats is a diagnostic (never copied, never varied). The built-in list (nothing set) is unchanged.
    {
        const auto builtIn = BuildExperimentVariants(LiveSettings{});
        CHECK(builtIn.size() == 6);
        for (const auto& bv : builtIn) CHECK(!bv.exp.directDraw && !bv.exp.fullPrepass && !bv.exp.stateSort);
        LiveSettings dd;
        dd.directDraw = true;
        dd.geometryStats = true;
        const auto v1 = BuildExperimentVariants(dd);
        CHECK(v1.size() == 2 && v1[0].name == "game values" && v1[1].name == "DirectDraw=1" && v1[1].exp.directDraw &&
              !v1[1].exp.geometryStats);
        LiveSettings all3;
        all3.directDraw = all3.fullPrepass = all3.stateSort = true;
        const auto v3 = BuildExperimentVariants(all3);
        CHECK(v3.size() == 5 && v3[1].name == "DirectDraw=1" && v3[2].name == "FullPrepass=1" &&
              v3[3].name == "StateSort=1" && v3[4].name == "all together");
        if (v3.size() == 5) {
            CHECK(v3[2].exp.fullPrepass && !v3[2].exp.directDraw && !v3[2].exp.stateSort);
            CHECK(v3[4].exp.directDraw && v3[4].exp.fullPrepass && v3[4].exp.stateSort);
        }
        // a drop rule removes each one from the list
        const auto noSort = BuildExperimentVariants(all3, [](LiveSettings& l) { l.stateSort = false; });
        CHECK(noSort.size() == 4 && noSort[1].name == "DirectDraw=1" && noSort[2].name == "FullPrepass=1" &&
              noSort[3].name == "all together" && !noSort[3].exp.stateSort);
        CHECK(BuildExperimentVariants(all3, [](LiveSettings& l) { l.directDraw = false; })[1].name == "FullPrepass=1");
        const auto onlySort = BuildExperimentVariants(all3, [](LiveSettings& l) { l.directDraw = l.fullPrepass = false; });
        CHECK(onlySort.size() == 2 && onlySort[1].name == "StateSort=1");
        // with the real drop rule (drawsort::DropUnavailableGeometry): nothing available -> no geometry variant
        const auto none3 = BuildExperimentVariants(all3, [](LiveSettings& l) {
            drawsort::DropUnavailableGeometry(l, drawsort::GeometryAvailability{});
        });
        CHECK(none3.size() == 1);
        // CopyExperiments: the three are copied, GeometryStats is not (F6 / F5 do not touch the diagnostic)
        LiveSettings dst3;
        dst3.geometryStats = true;
        LiveSettings src3 = all3;
        src3.geometryStats = false;
        CopyExperiments(dst3, src3);
        CHECK(dst3.directDraw && dst3.fullPrepass && dst3.stateSort && dst3.geometryStats);
        CopyExperiments(dst3, GameExperiments());
        CHECK(!dst3.directDraw && !dst3.fullPrepass && !dst3.stateSort && dst3.geometryStats);
        LiveSettings mix;
        mix.ssr = false;
        mix.lodScale = 1.25f;
        mix.directDraw = mix.stateSort = true;
        CHECK(DescribeExperiments(mix) == "SSR=0 LodScale=1.25 DirectDraw=1 StateSort=1");
        LiveSettings gs;
        gs.geometryStats = true;
        CHECK(DescribeExperiments(gs) == "none");
    }
}

void ProbeStubTests() {
    NearPage page;
    const auto* self = reinterpret_cast<const uint8_t*>(&ProbeTarget);
    CHECK(page.Init(self, self + 1));
    using Fn = double (*)(int64_t, double, int64_t, double, int64_t, double, int64_t);
    const Fn direct = &ProbeTarget;
    const double want = direct(1, 2.5, 3, 4.25, 5, 6.5, 7);
    uint8_t* stub = page.AddProbe(reinterpret_cast<const void*>(&ProbeTarget), &ProbeCallback, 0x1234);
    CHECK(stub != nullptr);
    if (stub) {
        const auto viaProbe = reinterpret_cast<Fn>(stub);
        CHECK(viaProbe(1, 2.5, 3, 4.25, 5, 6.5, 7) == want);
        CHECK(g_probeId == 0x1234 && g_probeHits == 1);
        CHECK(viaProbe(-9, 0.5, 8, -1.0, 0, 2.0, -3) == direct(-9, 0.5, 8, -1.0, 0, 2.0, -3) && g_probeHits == 2);
    }
    // many probes fit (one per detail marker, ~40)
    int made = 0;
    for (uint32_t i = 0; i < 64; ++i) made += page.AddProbe(reinterpret_cast<const void*>(&ProbeTarget), &ProbeCallback, i) != nullptr;
    CHECK(made == 64);
    CHECK(page.AddProbe(nullptr, &ProbeCallback, 0) == nullptr);

    // Phase 6b LOD cave, run for real: a harness loads xmm4 (squared distances), xmm3 (radii) and rax (&zero4),
    // jumps to the cave, and the cave jumps back to the harness, which stores xmm4.
    alignas(16) static float k4[4] = {1.5f, 1.5f, 1.5f, 1.5f};
    alignas(16) static const float zero4[4] = {0, 0, 0, 0};
    uint8_t* const cave = page.NextAddress();
    uint8_t* const harness = cave + 32;  // the cave is 27 bytes, padded to 32
    uint8_t* const resume = harness + 14;
    const auto code = DistanceScaleCave(cave, resume, k4);
    CHECK(code.size() == 27 && code[0] == 0x0F && code[1] == 0x51 &&
          Rel32Target(code.data() + 22, 1, 5) - code.data() == resume - cave);  // jmp back lands on `resume`
    CHECK(DistanceScaleCave(cave, resume, k4 + 1).empty());  // unaligned constant refused
    const bool placed = code.size() == 27 && page.AddCode(code) == cave;
    CHECK(placed);
    if (placed) {
        std::vector<uint8_t> h = {0x0F, 0x10, 0x21,        // movups xmm4,[rcx]
                                  0x0F, 0x10, 0x1A,        // movups xmm3,[rdx]
                                  0x4C, 0x89, 0xC0,        // mov rax,r8
                                  0xE9, 0, 0, 0, 0,        // jmp cave
                                  0x41, 0x0F, 0x11, 0x21,  // resume: movups [r9],xmm4
                                  0xC3};                   // ret
        const int32_t disp = static_cast<int32_t>(cave - resume);
        std::memcpy(&h[10], &disp, 4);
        CHECK(page.AddCode(h) == harness);
        using Run = void (*)(const float*, const float*, const float*, float*);
        const float d2[4] = {100.f, 400.f, 4.f, 0.f}, r[4] = {2.f, 5.f, 3.f, 0.f};
        float out[4] = {-1, -1, -1, -1};
        reinterpret_cast<Run>(harness)(d2, r, zero4, out);
        // max((sqrt(d2) - r) * k, 0)
        CHECK(Near(out[0], 12.f) && Near(out[1], 22.5f) && out[2] == 0.f && out[3] == 0.f);
        k4[0] = k4[1] = k4[2] = k4[3] = 1.f;  // live change, read on every run
        reinterpret_cast<Run>(harness)(d2, r, zero4, out);
        CHECK(Near(out[0], 8.f) && Near(out[1], 15.f));
    }
}

void CmdBufTests() {
    std::vector<std::vector<uint8_t>> chunks;
    g_fakeChunks = &chunks;
    g_growCalls = 0;
    CmdBuf cb{};
    cb.tailLink = &cb.head;  // fresh list: no chunk yet (cursor = end = 0), like after FUN_1404253F0
    // first node needs a chunk
    NodeHeader* a = AppendNode(&cb, 0x18, FakeGrow, CountNode);
    CHECK(a && g_growCalls == 1 && cb.head == a && a->next == nullptr && a->fn == CountNode);
    CHECK(reinterpret_cast<uintptr_t>(a) % 8 == 0);
    // an engine node of odd size, then ours: 8-byte aligned and linked in order
    NodeHeader* e = AppendNode(&cb, 0x13, FakeGrow, EngineNode);
    NodeHeader* b = AppendNode(&cb, 0x40, FakeGrow, CountNode);
    CHECK(e && b && a->next == e && e->next == b && reinterpret_cast<uintptr_t>(b) % 8 == 0);
    CHECK(reinterpret_cast<uint8_t*>(b) >= reinterpret_cast<uint8_t*>(e) + 0x13);
    // crossing into a new chunk keeps the chain
    NodeHeader* big = AppendNode(&cb, 300, FakeGrow, CountNode);
    CHECK(big && b->next == big && g_growCalls == 2 && cb.tailLink == &big->next);
    // walk like the RHI Thread (next read before fn)
    g_nodeRuns = 0;
    for (auto* n = static_cast<NodeHeader*>(cb.head); n;) {
        auto* next = static_cast<NodeHeader*>(n->next);
        n->fn(n);
        n = next;
    }
    CHECK(g_nodeRuns == 3);
    // refusals: bad size, no list
    CHECK(AppendNode(&cb, 8, FakeGrow, CountNode) == nullptr);
    CmdBuf none{};
    CHECK(AppendNode(&none, 0x20, FakeGrow, CountNode) == nullptr);

    // InsertNode: linked at an earlier link (in front of what was recorded after it), the tail stays right
    {
        CmdBuf l{};
        l.tailLink = &l.head;
        NodeHeader* x = AppendNode(&l, 0x20, FakeGrow, EngineNode);
        void** const link0 = l.tailLink;  // like HookTaa: before the TAA records
        NodeHeader* t1 = AppendNode(&l, 0x20, FakeGrow, EngineNode);
        NodeHeader* t2 = AppendNode(&l, 0x20, FakeGrow, EngineNode);
        NodeHeader* s = InsertNode(&l, link0, 0x28, FakeGrow, CountNode);
        CHECK(s && x->next == s && s->next == t1 && t1->next == t2 && t2->next == nullptr && l.tailLink == &t2->next);
        NodeHeader* after = AppendNode(&l, 0x20, FakeGrow, EngineNode);  // later nodes still go to the end
        CHECK(after && t2->next == after && after->next == nullptr);
        NodeHeader* h = InsertNode(&l, &l.head, 0x20, FakeGrow, CountNode);  // at the head
        CHECK(h && l.head == h && h->next == x);
        NodeHeader* e2 = InsertNode(&l, l.tailLink, 0x20, FakeGrow, CountNode);  // at the tail = append
        CHECK(e2 && after->next == e2 && l.tailLink == &e2->next);
        NodeHeader* big2 = InsertNode(&l, link0, 400, FakeGrow, CountNode);  // needs a new chunk
        CHECK(big2 && x->next == big2 && big2->next == s && l.tailLink == &e2->next);
        size_t n = 0;
        for (auto* p = static_cast<NodeHeader*>(l.head); p; p = static_cast<NodeHeader*>(p->next)) ++n;
        CHECK(n == 8);  // h x big2 s t1 t2 after e2
        CHECK(InsertNode(&l, nullptr, 0x20, FakeGrow, CountNode) == nullptr);
        CHECK(InsertNode(&l, link0, 8, FakeGrow, CountNode) == nullptr && x->next == big2 && l.tailLink == &e2->next);
    }
    g_fakeChunks = nullptr;
}

// ---------------- 0.10.0: upscaler in-place output ----------------
// Model of the images: what the post chain shows and what each TAA draw reads, with the 0.9.0 copy and in place.
enum class SceneKind {
    Upscaler,         // upscaler node recorded and evaluated, the TAA draw gated
    UpscalerUngated,  // upscaler node, the TAA draws (SkipGameTaa=0 or the gate refused the node pattern)
    EvalFail,         // upscaler node, gated, its evaluation fails (sets the fault)
    FaultBefore,      // upscaler node recorded before the fault was seen: the gate lets the TAA draw, the node does
                      // nothing
    Taa,              // no upscaler node (upscaler off, skipped, stalled, halted)
    Half,             // no TAA call (taa.half_gate): the post chain re-reads history[idx]
    Resize,           // the engine re-creates both history objects (resize / AA mode change), index back to 0
    Recreate,         // the mod recreates the upscaler feature (new, black output): only after a resize (output size
                      // change)
};
struct ImageSim {
    explicit ImageSim(bool inPlace) : inPlace(inPlace) {}
    bool inPlace;
    int hist[2] = {1, 2}, out = 0, idx = 0, token = 100;
    uintptr_t res[2] = {0x1000, 0x2000};
    uint32_t histW = 64, histH = 32, outW = 64, outH = 32;
    inplace::Tracker tr;
    std::vector<int> shown, taaReads;
    int seeds = 0, inPlaceFrames = 0, copies = 0;

    inplace::ObjState Obj(int i) const { return {reinterpret_cast<const void*>(res[i]), histW, histH}; }
    void Show(int i, inplace::Post p) {
        const bool sub = p == inplace::Post::SubstituteArmed || p == inplace::Post::SubstituteStale;
        shown.push_back(sub ? out : hist[i]);
    }
    void Scene(SceneKind k, bool upscaling, bool want) {
        using inplace::Copy;
        using inplace::Post;
        tr.SceneStart();
        if (k == SceneKind::Resize) {
            res[0] += 0x10000, res[1] += 0x10000;
            histW += 8;
            hist[0] = ++token, hist[1] = ++token;
            idx = 0;
            return;
        }
        if (k == SceneKind::Recreate) {
            tr.Invalidate();
            out = 0;
            outW = histW, outH = histH;
            return;
        }
        if (k == SceneKind::Half) {
            Show(idx, inPlace ? tr.OnPost(idx, Obj(idx), outW, outH) : Post::Keep);
            return;
        }
        const int before = idx;
        idx ^= 1;
        const bool node = k != SceneKind::Taa;
        const bool gated = node && k != SceneKind::UpscalerUngated;
        const bool draws = !gated || k == SceneKind::FaultBefore;
        // record time: arm or seed, then the post chain's decision (the node's flag is set before the list runs)
        bool seed = false;
        if (inPlace) {
            if (gated && want)
                tr.Arm(idx);
            else
                seed = tr.SeedNeeded(before, Obj(before), outW, outH);
        }
        const Post p = inPlace ? tr.OnPost(idx, Obj(idx), outW, outH) : Post::Keep;
        // run time: seed, TAA draw, upscaler node, post chain
        if (seed) hist[before] = out, ++seeds;
        if (draws) {
            taaReads.push_back(hist[before]);
            hist[idx] = hist[before] * 31 + ++token;
        }
        if (node) {
            const bool ran = k != SceneKind::FaultBefore, ok = ran && k != SceneKind::EvalFail;
            if (ok) out = ++token;
            const bool nodeInPlace = p == Post::SubstituteArmed;
            const Copy c = inplace::NodeCopy(nodeInPlace, ran, ok, upscaling, gated);
            if (c == Copy::OutputToHistory) hist[idx] = out, ++copies;
            if (c == Copy::HistoryToOutput) out = hist[idx];
            if (ok && nodeInPlace) ++inPlaceFrames;
        }
        Show(idx, p);
    }
};

void InPlaceTests() {
    using inplace::Copy;
    using inplace::NodeCopy;
    using inplace::Post;
    static_assert(inplace::kObjSize == layout::kTexObjectStride && inplace::kObjResource == layout::kTexResource);
    // the fake object: the engine's with the texture and view replaced, UAV and RTV cleared
    {
        uint8_t src[inplace::kObjSize], dst[inplace::kObjSize];
        for (size_t i = 0; i < sizeof(src); ++i) src[i] = static_cast<uint8_t>(i * 7 + 3);
        void* const res = reinterpret_cast<void*>(0x1122334455667788ull);
        void* const srv = reinterpret_cast<void*>(0x99AABBCCDDEEFF00ull);
        inplace::BuildPostInput(dst, src, res, srv);
        bool rest = true;
        for (size_t i = 0; i < sizeof(src); ++i) {
            const bool replaced = (i >= 0x10 && i < 0x28) || (i >= 0x50 && i < 0x58);
            if (!replaced && dst[i] != src[i]) rest = false;
        }
        void *r = nullptr, *v = nullptr, *u = &r, *t = &r;
        std::memcpy(&r, dst + 0x10, 8);
        std::memcpy(&v, dst + 0x18, 8);
        std::memcpy(&u, dst + 0x20, 8);
        std::memcpy(&t, dst + 0x50, 8);
        CHECK(rest && r == res && v == srv && u == nullptr && t == nullptr);
        uint32_t w = 3440, h = 1440;
        std::memcpy(src + 0x30, &w, 4);
        std::memcpy(src + 0x34, &h, 4);
        std::memcpy(src + 0x10, &res, 8);
        const inplace::ObjState st = inplace::ReadObj(src);
        CHECK(st.resource == res && st.w == 3440 && st.h == 1440);
    }
    // the post chain's decision, both history indices
    const inplace::ObjState o0{reinterpret_cast<void*>(0x1000), 64, 32}, o1{reinterpret_cast<void*>(0x2000), 64, 32};
    for (int i = 0; i < 2; ++i) {
        const inplace::ObjState& oi = i ? o1 : o0;
        const inplace::ObjState& other = i ? o0 : o1;
        inplace::Tracker t;
        CHECK(t.OnPost(i, oi, 64, 32) == Post::Keep && t.stale() == -1);  // nothing armed
        t.Arm(i);
        CHECK(t.OnPost(i, oi, 64, 32) == Post::SubstituteArmed && t.stale() == i && t.armed() == -1);
        CHECK(t.OnPost(i, oi, 64, 32) == Post::SubstituteStale && t.stale() == i);  // no TAA: same object again
        CHECK(t.SeedNeeded(i, oi, 64, 32) && !t.SeedNeeded(i ^ 1, other, 64, 32));
        CHECK(!t.SeedNeeded(i, {oi.resource, 72, 32}, 64, 32));                     // resized
        CHECK(!t.SeedNeeded(i, {reinterpret_cast<void*>(0x9000), 64, 32}, 64, 32));  // re-created
        CHECK(!t.SeedNeeded(i, oi, 72, 32));                                         // output of another size
        CHECK(t.OnPost(i ^ 1, other, 64, 32) == Post::Keep && t.stale() == -1);    // a TAA ran without the upscaler
        CHECK(!t.SeedNeeded(i, oi, 64, 32));
        t.Arm(i);
        CHECK(t.OnPost(i ^ 1, other, 64, 32) == Post::Mismatch && t.stale() == -1);  // armed, other object
        t.Arm(i);
        CHECK(t.OnPost(-1, {}, 64, 32) == Post::Mismatch && t.stale() == -1);        // not a history object
        t.Arm(i);
        CHECK(t.OnPost(i, {oi.resource, 64, 40}, 64, 32) == Post::Mismatch);         // the chain's size differs
        t.Arm(i);
        CHECK(t.OnPost(i, oi, 64, 32) == Post::SubstituteArmed);
        CHECK(t.OnPost(i, {reinterpret_cast<void*>(0x9000), 64, 32}, 64, 32) == Post::Keep && t.stale() == -1);
        t.Arm(i);
        t.SceneStart();  // an arm the post chain never consumed
        CHECK(t.armed() == -1 && t.OnPost(i, oi, 64, 32) == Post::Keep);
        t.Arm(i);
        CHECK(t.OnPost(i, oi, 64, 32) == Post::SubstituteArmed);
        t.Invalidate();  // feature recreated
        CHECK(t.stale() == -1 && !t.SeedNeeded(i, oi, 64, 32) && t.OnPost(i, oi, 64, 32) == Post::Keep);
    }
    // the node's copy: without in place exactly the 0.9.0 rules; in place, a success copies nothing and a fault seen
    // before a native-scale node shows the TAA image through the output
    for (int m = 0; m < 16; ++m) {
        const bool ran = m & 1, ok = (m & 2) && ran, up = (m & 4) != 0, gated = (m & 8) != 0;
        const Copy old = ran && ok ? Copy::OutputToHistory
                         : ran     ? (up || gated ? Copy::OutputToHistory : Copy::None)
                                   : (up ? Copy::OutputToHistory : Copy::None);
        CHECK(NodeCopy(false, ran, ok, up, gated) == old);
        const Copy now = NodeCopy(true, ran, ok, up, gated);
        if (ran && ok)
            CHECK(now == Copy::None);
        else if (!ran && !up)
            CHECK(now == Copy::HistoryToOutput);
        else
            CHECK(now == old);
    }
    // whole sequences: in place shows the same images and feeds every TAA draw the same history as 0.9.0
    const auto run = [](const std::vector<SceneKind>& seq, const std::vector<bool>& want, bool up, ImageSim* outSim) {
        ImageSim a(false), b(true);
        for (size_t i = 0; i < seq.size(); ++i) {
            a.Scene(seq[i], up, true);
            b.Scene(seq[i], up, want.empty() ? true : want[i]);
        }
        if (outSim) *outSim = b;
        return a.shown == b.shown && a.taaReads == b.taaReads;
    };
    using K = SceneKind;
    {
        ImageSim s(true);
        // steady upscaler: every frame in place, no seed; F10 off: one seed, then the TAA alone
        CHECK(run({K::Upscaler, K::Upscaler, K::Upscaler, K::Taa, K::Taa, K::Upscaler}, {}, false, &s));
        CHECK(s.inPlaceFrames == 4 && s.seeds == 1 && s.copies == 0);
        // half-gate scenes re-read
        CHECK(run({K::Upscaler, K::Half, K::Half, K::Upscaler, K::Half, K::Taa}, {}, true, &s));
        CHECK(s.seeds == 1 && s.inPlaceFrames == 2);
        // live off and on
        CHECK(run({K::Upscaler, K::Upscaler, K::Upscaler, K::Upscaler}, {true, false, false, true}, false, &s));
        CHECK(s.seeds == 1 && s.inPlaceFrames == 2 && s.copies == 2);
        CHECK(run({K::Upscaler, K::UpscalerUngated, K::Upscaler}, {}, false, &s) && s.seeds == 1);
        for (const bool up : {false, true}) {  // a failure, the armed frame recorded before it was seen, the TAA
            CHECK(run({K::Upscaler, K::EvalFail, K::FaultBefore, K::Taa, K::Taa, K::Upscaler, K::Upscaler}, {}, up,
                      &s));
            CHECK(run({K::Upscaler, K::Upscaler, K::EvalFail, K::Half, K::Taa, K::Upscaler}, {}, up, &s));
        }
        // re-creations: no seed into the new objects, no stale re-read of the old output
        CHECK(run({K::Upscaler, K::Resize, K::Half, K::Taa, K::Recreate, K::Upscaler, K::Upscaler}, {}, false, &s) &&
              s.seeds == 0);
        CHECK(run({K::Upscaler, K::Resize, K::Recreate, K::Half, K::Taa, K::Upscaler}, {}, false, &s) &&
              s.seeds == 0);
    }
    // random sequences (deterministic); a fault is followed by at most one armed frame, then no upscaler node until
    // the toggle key; after a resize no upscaler node until the feature is recreated
    std::mt19937 rng(12345);
    for (int trial = 0; trial < 200; ++trial) {
        std::vector<SceneKind> seq;
        std::vector<bool> want;
        bool halted = false, resized = false;
        const bool up = trial & 1;
        for (int i = 0; i < 60; ++i) {
            const uint32_t r = rng() % 100;
            SceneKind k;
            if (resized)
                k = r < 70 ? K::Taa : r < 80 ? K::Half : K::Recreate;
            else if (halted)
                k = r < 60 ? K::Taa : r < 75 ? K::Half : K::Upscaler;  // Upscaler = the toggle key retried
            else
                k = r < 55   ? K::Upscaler
                    : r < 65 ? K::Taa
                    : r < 75 ? K::Half
                    : r < 80 ? K::UpscalerUngated
                    : r < 86 ? K::EvalFail
                    : r < 90 ? K::Resize
                             : K::Upscaler;
            if (k == K::Recreate) resized = false;
            if (k == K::Resize) resized = true;
            halted = k == K::EvalFail || (halted && k != K::Upscaler);
            seq.push_back(k);
            want.push_back(rng() % 8 != 0);
            if (k == K::EvalFail && rng() % 2) {
                seq.push_back(K::FaultBefore);
                want.push_back(true);
            }
        }
        const bool same = run(seq, want, up, nullptr);
        if (!same) std::printf("FAIL in-place image sequence, trial %d\n", trial);
        CHECK(same);
    }
    // the hashes the post-chain checks compare (FNV-1a 64), skipped bytes hashed as zeros
    CHECK(pinned::Fnv1a(nullptr, 0) == 0xCBF29CE484222325ull);
    CHECK(pinned::Fnv1a(reinterpret_cast<const uint8_t*>("a"), 1) == 0xAF63DC4C8601EC8Cull);
    CHECK(pinned::Fnv1a(reinterpret_cast<const uint8_t*>("foobar"), 6) == 0x85944171F73967E8ull);
    {
        uint8_t buf[32];
        for (int i = 0; i < 32; ++i) buf[i] = static_cast<uint8_t>(i + 1);
        ImageInfo fake;
        fake.base = buf;
        const pinned::HashedRange r{4, 20, 8, 12, 0};
        const uint64_t h = pinned::RangeHash(fake, r);
        uint8_t z[16];
        std::memcpy(z, buf + 4, 16);
        std::memset(z + 4, 0, 4);
        CHECK(h == pinned::Fnv1a(z, 16));
        buf[9] ^= 0xFF;  // inside the skipped bytes: same hash
        CHECK(pinned::RangeHash(fake, r) == h);
        buf[12] ^= 0xFF;  // right after them: different
        CHECK(pinned::RangeHash(fake, r) != h);
        CHECK(pinned::RangeHash(fake, {4, 20, 0, 0, 0}) == pinned::Fnv1a(buf + 4, 16));
    }
}

// ---------------- Phase 2: reprojection / validation math ----------------
// 0.11.0: StateSort's order, the census, the node kinds, the log text and the two write windows (pure).
char g_tok[128];  // fake engine pointers: distinct addresses in increasing order
const void* T(int i) { return &g_tok[i]; }
drawsort::DrawItem Item(int tech, int mat, int geom, uint8_t flags, int node, float dist = 10.f) {
    drawsort::DrawItem d;
    d.tech = T(tech);
    d.mat = T(10 + mat);
    d.geom = T(30 + geom);
    d.node = T(60 + node);
    d.flags = flags;
    d.distance = dist;
    return d;
}

void DrawSortTests() {
    using namespace drawsort;
    const auto nodes = [](const std::vector<DrawItem>& v) {
        std::vector<const void*> n;
        for (const auto& d : v) n.push_back(d.node);
        return n;
    };
    // technique runs keep their order and their items: A A A B B A
    {
        std::vector<DrawItem> v = {Item(0, 3, 0, 0, 0), Item(0, 2, 0, 0, 1), Item(0, 1, 0, 0, 2),
                                   Item(1, 2, 0, 0, 3), Item(1, 1, 0, 0, 4), Item(0, 0, 0, 0, 5)};
        CHECK(SortWithinRuns(v));
        CHECK(v[0].tech == T(0) && v[1].tech == T(0) && v[2].tech == T(0) && v[3].tech == T(1) && v[4].tech == T(1) &&
              v[5].tech == T(0));
        CHECK((nodes(v) == std::vector<const void*>{T(62), T(61), T(60), T(64), T(63), T(65)}));
        CHECK(Moved(v) == 4 && v[5].order == 5);
    }
    // the EQUAL depth class is the first key (it never splits a run): A(plain,m2) A(fade,m1) A(plain,m1)
    {
        std::vector<DrawItem> v = {Item(0, 2, 0, 0, 0), Item(0, 1, 0, kFade, 1), Item(0, 1, 0, 0, 2)};
        CHECK(SortWithinRuns(v));
        CHECK((nodes(v) == std::vector<const void*>{T(62), T(60), T(61)}));
        CHECK(EqualDepth(Item(0, 0, 0, kInstanced, 0)) && EqualDepth(Item(0, 0, 0, kType1, 0)) &&
              EqualDepth(Item(0, 0, 0, kFade, 0)) && !EqualDepth(Item(0, 0, 0, kSkinned | kStencil, 0)));
    }
    // key order inside a run: depth class, variant (skinned/instanced), stencil bit, material, geometry
    {
        std::vector<DrawItem> v = {Item(0, 1, 1, kSkinned, 0), Item(0, 1, 1, kStencil, 1), Item(0, 2, 1, 0, 2),
                                   Item(0, 1, 2, 0, 3),        Item(0, 1, 1, 0, 4),        Item(0, 1, 1, kInstanced, 5)};
        CHECK(SortWithinRuns(v));
        CHECK((nodes(v) == std::vector<const void*>{T(64), T(63), T(62), T(61), T(60), T(65)}));
    }
    // stable: equal keys keep the input order; the result is a permutation of the same nodes
    {
        std::vector<DrawItem> v = {Item(0, 1, 1, 0, 0), Item(0, 2, 1, 0, 1), Item(0, 1, 1, 0, 2),
                                   Item(0, 2, 1, 0, 3), Item(0, 1, 1, 0, 4)};
        auto before = nodes(v);
        CHECK(SortWithinRuns(v));
        CHECK((nodes(v) == std::vector<const void*>{T(60), T(62), T(64), T(61), T(63)}));
        auto after = nodes(v);
        std::sort(before.begin(), before.end());
        std::sort(after.begin(), after.end());
        CHECK(before == after);
        // sorted again: unchanged, false
        const auto once = nodes(v);
        CHECK(!SortWithinRuns(v) && nodes(v) == once && Moved(v) == 0);
    }
    // Long runs (> 32 items: MSVC's std::sort leaves insertion sort, which is stable by itself, for introsort), so a
    // broken tie-break in KeyLess shows up. The reference is std::stable_sort by KeyLess without the order field.
    {
        static char longTok[256];  // distinct node addresses, increasing with the input position
        const auto keyOnly = [](DrawItem a, DrawItem b) {
            a.order = b.order = 0;
            return KeyLess(a, b);
        };
        const auto stableRef = [&](std::vector<DrawItem> in) {
            std::stable_sort(in.begin(), in.end(), keyOnly);
            return in;
        };
        // one technique, 200 items, 3 alternating keys: equal-key items keep their input node order
        std::vector<DrawItem> v;
        for (int i = 0; i < 200; ++i) {
            DrawItem d = Item(0, (i * 7) % 3, 0, 0, 0);
            d.node = &longTok[i];
            v.push_back(d);
        }
        const auto ref = stableRef(v);
        CHECK(SortWithinRuns(v));
        CHECK(nodes(v) == nodes(ref));
        size_t groups = 1;
        for (size_t i = 1; i < v.size(); ++i) {
            if (keyOnly(v[i - 1], v[i])) {
                ++groups;
                continue;
            }
            CHECK(!keyOnly(v[i], v[i - 1]));  // sorted
            CHECK(v[i - 1].node < v[i].node);  // equal key: input order kept
        }
        CHECK(groups == 3);
        // deterministic: a shuffled copy of the run gives the stable order of the shuffled input, node for node
        std::vector<DrawItem> w;
        for (int i = 0; i < 200; ++i) {
            DrawItem d = Item(0, i % 5, i % 3,
                              static_cast<uint8_t>((i % 7 == 0 ? kStencil : 0) | (i % 11 == 0 ? kFade : 0)), 0);
            d.node = &longTok[i];
            w.push_back(d);
        }
        std::mt19937 rng(7);
        std::shuffle(w.begin(), w.end(), rng);
        const auto wref = stableRef(w);
        SortWithinRuns(w);
        CHECK(nodes(w) == nodes(wref));
        for (size_t i = 1; i < w.size(); ++i) CHECK(!KeyLess(w[i], w[i - 1]));
    }
    {
        std::vector<DrawItem> empty;
        CHECK(!SortWithinRuns(empty) && empty.empty());
        std::vector<DrawItem> one = {Item(0, 0, 0, 0, 0)};
        CHECK(!SortWithinRuns(one) && one[0].node == T(60));
    }
    // the engine's fade rule (comiss / ucomiss: NaN is no fade for the first test, fade for the second)
    const float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(!EngineFade(1.f, 1.f) && EngineFade(0.5f, 1.f) && EngineFade(1.f, 0.5f) && !EngineFade(2.f, 1.f) &&
          !EngineFade(nan, 1.f) && EngineFade(1.f, nan));
    // the multi-thread path needs mt, more than 100 items (unsigned jbe) and the GPU-cull recorders
    CHECK(SortableScene(true, 101, true, true) == SortSkip::None);
    CHECK(SortableScene(true, 100, true, true) == SortSkip::SingleThread);
    CHECK(SortableScene(false, 5000, true, true) == SortSkip::SingleThread);
    CHECK(SortableScene(true, 5000, false, true) == SortSkip::NoGpuCull);
    CHECK(SortableScene(true, 5000, true, false) == SortSkip::NoArray);

    // census of 10 known items
    {
        std::vector<DrawItem> v = {
            Item(0, 1, 1, 0, 0, 5.f),          Item(0, 1, 1, 0, 1, 30.f),
            Item(0, 1, 2, kStencil, 2, 30.0001f), Item(0, 2, 2, kFade, 3, 100.f),
            Item(1, 2, 2, kInstanced | kGpuInstanced, 4, 1.f), Item(1, 3, 3, kInstanced, 5, 50.f),
            Item(1, 3, 3, kSkinned, 6, 10.f),  Item(0, 1, 1, kType1, 7, 200.f),
            Item(0, 1, 1, 0, 8, 40.f),         Item(2, 4, 4, 0, 9, 20.f)};
        v[6].altIb = true;
        v[7].noArgs = true;
        std::vector<const void*> scratch;
        const Census c = TakeCensus(v, scratch);
        CHECK(c.items == 10 && c.runs == 4 && c.subRuns == 7);
        CHECK(c.distinctTech == 3 && c.distinctMat == 4 && c.distinctGeom == 4);
        CHECK(c.adjSameMat == 5 && c.adjSameGeom == 5 && c.adjSameBoth == 4);
        CHECK(c.gpuInstanced == 1 && c.cpuInstanced == 1 && c.plain == 8);
        CHECK(c.skinned == 1 && c.fade == 1 && c.type1 == 1 && c.stencil == 1);
        CHECK(c.ordinary == 6 && c.nearAll == 5 && c.nearOrdinary == 4);  // 30.0 counts, 30.0001 does not
        CHECK(c.altIb == 1 && c.noArgs == 1);
        Census sum = c;
        sum += c;
        CHECK(sum.items == 20 && sum.adjSameBoth == 8 && sum.nearOrdinary == 8);
        CHECK(TakeCensus({}, scratch).items == 0 && TakeCensus({}, scratch).runs == 0);
        // interleaved materials: the sort makes neighbours share them
        std::vector<DrawItem> m = {Item(0, 1, 1, 0, 0), Item(0, 2, 1, 0, 1), Item(0, 1, 1, 0, 2), Item(0, 2, 1, 0, 3)};
        const Census b = TakeCensus(m, scratch);
        SortWithinRuns(m);
        const Census a = TakeCensus(m, scratch);
        CHECK(b.adjSameMat == 0 && a.adjSameMat == 2 && a.adjSameBoth == 2 && a.distinctMat == b.distinctMat);

        // log text: one census scene of the 10 items (8 scenes seen), not sorted
        const std::string t = FormatCensus(c, c, 1, 0, 8, 0.126);
        CHECK(t.rfind("geometry, environment (b5, 1 of 8 scenes sampled, averages): 10 items in 4 technique runs (7 "
                      "split by depth test) | distinct: 3 techniques, 4 materials, 4 geometries | adjacent same "
                      "material 56% -> 56%, same geometry 56% -> 56%, both 44% -> 44% (if sorted) | GPU-instanced 10%, "
                      "CPU-instanced 10%, plain 80% (skinned 10%, fade 10%, type-1 10%, stencil bit 10%) | within 30 m: "
                      "50% of all, 67% of the ordinary items (60% of all;",
                      0) == 0);
        CHECK(t.find("alt IB 1, no args index 1 | cost 0.13 ms per sampled scene") != std::string::npos);
        CHECK(FormatCensus(c, c, 2, 2, 16, 0).find("(sorted)") != std::string::npos);
        CHECK(FormatCensus(c, c, 2, 1, 16, 0).find("(sorted in 1 of 2)") != std::string::npos);
        CHECK(FormatCensus(c, c, 0, 0, 16, 0).empty());
    }

    // node kinds: the thunk table (0x44F940..0x44FE5A)
    {
        using K = NodeKind;
        CHECK(KindOfFn(0x44F940) == K::DrawDirect && KindOfFn(0x44F960) == K::DrawInstanced &&
              KindOfFn(0x44F9A0) == K::DrawIndirect && KindOfFn(0x44F9E0) == K::SubList &&
              KindOfFn(0x44F9C0) == K::Query && KindOfFn(0x44FA10) == K::Flush);
        CHECK(KindOfFn(0x44FC10) == K::Shader && KindOfFn(0x44FD70) == K::Shader);
        CHECK(KindOfFn(0x44FBA0) == K::ConstantBuffer && KindOfFn(0x44FCB0) == K::ConstantBuffer);
        CHECK(KindOfFn(0x44FBD0) == K::ShaderResource && KindOfFn(0x44FCD0) == K::ShaderResource);
        CHECK(KindOfFn(0x44FBF0) == K::Sampler && KindOfFn(0x44FD00) == K::Sampler);
        for (const uint32_t r : {0x44FB60u, 0x44FB80u, 0x44FD30u, 0x44FC30u}) CHECK(KindOfFn(r) == K::InputAssembly);
        CHECK(KindOfFn(0x44FB40) == K::DepthStencil && KindOfFn(0x44FC50) == K::Raster && KindOfFn(0x44FA30) == K::Blend);
        for (const uint32_t r : {0x44FC70u, 0x44FD90u, 0x44FC90u}) CHECK(KindOfFn(r) == K::Targets);
        CHECK(KindOfFn(0x44FDB0) == K::Upload && KindOfFn(0x44FE20) == K::Upload);
        for (const uint32_t r : {0x44FA50u, 0x44FA80u, 0x44FAB0u, 0x44FAE0u, 0x44FB20u}) CHECK(KindOfFn(r) == K::Compute);
        CHECK(KindOfFn(0x44F950) == K::Other && KindOfFn(0) == K::Other && KindOfFn(0x1CDC20) == K::Other);
        int known = 0;
        for (uint32_t r = 0x44F940; r < 0x44FE5A; ++r) known += KindOfFn(r) != K::Other;
        CHECK(known == 31);

        NodeHist b5, b7;
        b5.kind[static_cast<int>(K::DrawDirect)] = 20;
        b5.kind[static_cast<int>(K::DrawIndirect)] = 60;
        b5.indirectCull = 50;
        b5.kind[static_cast<int>(K::Shader)] = 40;
        b5.kind[static_cast<int>(K::Other)] = 2;
        b5.kind[static_cast<int>(K::Query)] = 2;
        b7.kind[static_cast<int>(K::DrawInstanced)] = 4;
        CHECK(b5.Draws() == 80 && b5.Commands() == 124 && b7.Commands() == 4);
        CHECK(FormatHist(b5, b7, 2, true, false) ==
              "geometry, recorded commands per scene (2 scenes, between the pass marks; b7 targets/viewport/scissor "
              "setup counts in env b5): env b5 62 = draws 40 (direct "
              "10, instanced 0, indirect cull 25, indirect instance 5) + shaders 20 + CBs 0 + SRVs 0 + samplers 0 + IA "
              "0 + depth/stencil 0 + raster 0 + blend 0 + targets 0 + uploads 0 + other 2 ; characters b7 2 = draws 2 "
              "(direct 0, instanced 2, indirect cull 0, indirect instance 0) + shaders 0 + CBs 0 + SRVs 0 + samplers 0 "
              "+ IA 0 + depth/stencil 0 + raster 0 + blend 0 + targets 0 + uploads 0 + other 0");
        const std::string u = FormatHist(b5, NodeHist{}, 1, false, true);
        CHECK(u.rfind("geometry, recorded commands per scene (1 scenes, b5+b7 together: no detail marks found): b5+b7 "
                      "124 = draws 80",
                      0) == 0 &&
              u.find("characters") == std::string::npos && u.size() > 11 && u.substr(u.size() - 12) == " (truncated)");
        CHECK(FormatHist(b5, b7, 0, true, false).empty());
        NodeHist sum = b5;
        sum += b7;
        CHECK(sum.Draws() == 84 && sum.indirectCull == 50);
    }
    CHECK(FormatPrepass(3000, 9000, 4000, 2) ==
          "geometry, depth prepass: 1500 draws issued per scene (4500 commands) of 2000 b4 items counted (cnt.prepass, "
          "75%; the count covers buckets 5-8, so below 100% is normal)");
    CHECK(FormatPrepass(1, 1, 1, 0).empty());
    {
        SwitchStats s;
        CHECK(FormatSwitches(s).empty());
        s.ddScenes = 10, s.ddApplied = 9, s.ddIdle = 1;
        CHECK(FormatSwitches(s) ==
              "geometry, switches: DirectDraw applied in 9 of 10 scenes (1 without an occlusion cull or the GPU-cull "
              "path)");
        s.sortScenes = 10, s.sortRan = 8, s.sortItems = 8000, s.sortMoved = 2000, s.sortMs = 1.6;
        s.skipSingle = 1, s.skipNoGpuCull = 0, s.skipFault = 1;
        CHECK(FormatSwitches(s).find(" | StateSort ran in 8 of 10 scenes, 25% items moved, 0.20 ms CPU per sorted scene "
                                     "(not sortable: 1 single-thread path, 0 no GPU-cull path, 1 unreadable array)") !=
              std::string::npos);
        SwitchStats t = s;
        t += s;
        CHECK(t.sortRan == 16 && t.ddScenes == 20 && Near(t.sortMs, 3.2));
    }

    // DirectDraw's byte window
    {
        ByteWindow w;
        CHECK(w.Enter(1, true, true) && w.entered());
        CHECK(!w.Enter(1, true, true));  // already in
        CHECK(w.Leave(0) && !w.entered());
        CHECK(!w.Leave(0));              // nothing to give back
        CHECK(!w.Enter(0, true, true) && !w.Leave(0));  // no occlusion cull ran: left alone
        CHECK(!w.Enter(1, false, true) && !w.Enter(1, true, false) && !w.entered());  // off / no GPU-cull path
        CHECK(w.Enter(1, true, true) && !w.Leave(1) && !w.entered());  // the engine set it again: not touched
        CHECK(w.Enter(1, true, true));
        w.Cancel();
        CHECK(!w.entered() && !w.Leave(0));
    }
    // FullPrepass's vendor id
    {
        VendorSwitch v;
        auto x = v.Apply(0x1002, true);  // AMD: hidden for this scene
        CHECK(x.write && x.value == 0 && v.written() && !v.notAmd() && v.GameValue(0) == 0x1002);
        CHECK(!v.Apply(0, true).write);  // already written
        x = v.Restore(0);                // scene start: the engine's value back
        CHECK(x.write && x.value == 0x1002 && !v.written() && v.GameValue(0x1002) == 0x1002);
        CHECK(!v.Restore(0x1002).write);  // nothing pending
        // a device re-init during the window: its value is kept
        CHECK(v.Apply(0x1002, true).write);
        CHECK(!v.Restore(0x1002).write && !v.written());
        // switched off before the prepass (Apply with want = false): given back at once
        CHECK(v.Apply(0x1002, true).write);
        x = v.Apply(0, false);
        CHECK(x.write && x.value == 0x1002 && !v.written());
        CHECK(!v.Apply(0x1002, false).write && !v.Restore(0x1002).write);
        // not AMD: never written, flagged
        VendorSwitch nv;
        CHECK(!nv.Apply(0x10DE, true).write && nv.notAmd() && !nv.written() && nv.GameValue(0x10DE) == 0x10DE);
        CHECK(!nv.Apply(0, true).write && !nv.notAmd());  // no device yet: unknown
        CHECK(!nv.Restore(0).write);                      // a real 0 is not the mod's
        // a failed write leaves nothing pending
        VendorSwitch fv;
        CHECK(fv.Apply(0x1002, true).write);
        fv.WriteFailed();
        CHECK(!fv.written() && !fv.Restore(0).write);
    }
    // F5 drop rule
    {
        GeometryAvailability a;
        a.directDraw = a.stateSort = a.fullPrepass = true;
        a.vendor = 0x1002;
        LiveSettings l;
        l.directDraw = l.fullPrepass = l.stateSort = true;
        LiveSettings k = l;
        DropUnavailableGeometry(k, a);
        CHECK(k.directDraw && k.fullPrepass && k.stateSort);
        a.vendor = 0;  // no device yet: kept
        k = l;
        DropUnavailableGeometry(k, a);
        CHECK(k.fullPrepass);
        a.vendor = 0x10DE;
        k = l;
        DropUnavailableGeometry(k, a);
        CHECK(!k.fullPrepass && k.directDraw && k.stateSort);
        a.vendor = 0x1002;
        a.mt = false;
        k = l;
        DropUnavailableGeometry(k, a);
        CHECK(!k.stateSort && k.directDraw && k.fullPrepass);
        a.mt = true;
        a.gpuCull = false;
        k = l;
        DropUnavailableGeometry(k, a);
        CHECK(!k.stateSort && !k.directDraw && k.fullPrepass);
        a.gpuCull = true;
        a.directDraw = false;
        k = l;
        DropUnavailableGeometry(k, a);
        CHECK(!k.directDraw && k.stateSort);
        k = l;
        DropUnavailableGeometry(k, GeometryAvailability{});
        CHECK(!k.directDraw && !k.fullPrepass && !k.stateSort);
    }
}

Mat4 MatMul(const Mat4& a, const Mat4& b) {
    Mat4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            double v = 0;
            for (int k = 0; k < 4; ++k) v += static_cast<double>(a.m[4 * i + k]) * b.m[4 * k + j];
            r.m[4 * i + j] = static_cast<float>(v);
        }
    return r;
}
Mat4 Inverse(const Mat4& in) {  // Gauss-Jordan in double
    double a[4][8];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 8; ++j) a[i][j] = j < 4 ? in.m[4 * i + j] : (j - 4 == i ? 1.0 : 0.0);
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        for (int j = 0; j < 8; ++j) std::swap(a[c][j], a[p][j]);
        const double d = a[c][c];
        for (int j = 0; j < 8; ++j) a[c][j] /= d;
        for (int r = 0; r < 4; ++r)
            if (r != c) {
                const double f = a[r][c];
                for (int j = 0; j < 8; ++j) a[r][j] -= f * a[c][j];
            }
    }
    Mat4 o;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) o.m[4 * i + j] = static_cast<float>(a[i][j + 4]);
    return o;
}
// Engine projection: right-handed, w = -z_view, reverse-Z (near -> 1, far -> 0); jitter in P[0][2] / P[1][2] = -j.
// f = 0: infinite far plane (depth n / -z_view, sky at exactly 0).
Mat4 Projection(double fovY, double aspect, double n, double f, double jx = 0, double jy = 0) {
    Mat4 p;
    const double c = 1.0 / std::tan(fovY / 2);
    p.m[0] = static_cast<float>(c / aspect);
    p.m[5] = static_cast<float>(c);
    p.m[2] = static_cast<float>(-jx);
    p.m[6] = static_cast<float>(-jy);
    p.m[10] = f > 0 ? static_cast<float>(n / (f - n)) : 0.f;
    p.m[11] = f > 0 ? static_cast<float>(n * f / (f - n)) : static_cast<float>(n);
    p.m[14] = -1.f;
    return p;
}
// World -> view: rotation about Y by yaw, then translation (camera at eye).
Mat4 View(double yaw, double ex, double ey, double ez) {
    const double c = std::cos(yaw), s = std::sin(yaw);
    Mat4 v;
    v.m[0] = static_cast<float>(c), v.m[2] = static_cast<float>(-s);
    v.m[5] = 1.f;
    v.m[8] = static_cast<float>(s), v.m[10] = static_cast<float>(c);
    v.m[3] = static_cast<float>(-(c * ex - s * ez));
    v.m[7] = static_cast<float>(-ey);
    v.m[11] = static_cast<float>(-(s * ex + c * ez));
    v.m[15] = 1.f;
    return v;
}
struct Clip {
    double x, y, z, w;
};
Clip Transform(const Mat4& m, double x, double y, double z) {
    auto r = [&](int i) { return m.m[4 * i] * x + m.m[4 * i + 1] * y + m.m[4 * i + 2] * z + m.m[4 * i + 3]; };
    return {r(0), r(1), r(2), r(3)};
}

struct SynthFrame {
    ViewSnapshot snap;
    std::vector<VelocitySample> samples;
};
// Renders random world points with the engine's jittered camera and writes the velocity the G-buffer shaders
// would: ((prevClipJ/w - jitterPrev) - (ndcPix - jitterCur)) * (0.5, -0.5).
// The scene is rendered at half of a 3440x1440 output (render rectangle in the top-left of the full-size targets).
SynthFrame MakeFrame(double yawPrev, double yawCur, double moveZ, int count, unsigned seed) {
    const uint32_t W = 1720, H = 720;
    const double jx = (2 * Halton(3, 2) - 1) / W, jy = (2 * Halton(3, 3) - 1) / H;
    const double jxp = (2 * Halton(2, 2) - 1) / W, jyp = (2 * Halton(2, 3) - 1) / H;
    const Mat4 P = Projection(0.8727, double(W) / H, 0.1, 10000);
    const Mat4 Vp = View(yawPrev, 0, 1.6, 0), Vc = View(yawCur, 0, 1.6, moveZ);
    const Mat4 PAc = Projection(0.8727, double(W) / H, 0.1, 10000, jx, jy);
    const Mat4 PAp = Projection(0.8727, double(W) / H, 0.1, 10000, jxp, jyp);
    SynthFrame f;
    ViewSnapshot& s = f.snap;
    s.invVP = Inverse(MatMul(P, Vc));
    s.vpPrev = MatMul(P, Vp);
    s.vpCur = MatMul(P, Vc);
    s.projA = PAc;
    s.projB = P;
    s.jx = static_cast<float>(jx), s.jy = static_cast<float>(jy);
    s.jxPrev = static_cast<float>(jxp), s.jyPrev = static_cast<float>(jyp);
    s.jitterCounter = 4;  // index 3 used this frame
    s.renderW = s.globalRenderW = W;
    s.renderH = s.globalRenderH = H;
    s.fullW = 2 * W, s.fullH = 2 * H;
    s.scale = 0.5f;
    s.camValid = true;
    s.reverseZ = 1;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> u(-1.0, 1.0);
    const Mat4 VPc = MatMul(PAc, Vc), VPp = MatMul(PAp, Vp);
    while (static_cast<int>(f.samples.size()) < count) {
        const double wx = u(rng) * 40, wy = u(rng) * 10 + 2, wz = -(15 + (u(rng) + 1) * 30);
        const Clip c = Transform(VPc, wx, wy, wz), p = Transform(VPp, wx, wy, wz);
        if (c.w <= 0 || p.w <= 0) continue;
        const double ndcX = c.x / c.w, ndcY = c.y / c.w;
        const double px = (ndcX + 1) / 2 * W - 0.5, py = (1 - ndcY) / 2 * H - 0.5;
        if (px < 0 || py < 0 || px >= W - 1 || py >= H - 1) continue;
        VelocitySample v;
        v.depth = static_cast<float>(c.z / c.w);
        v.vx = static_cast<float>(((p.x / p.w - jxp) - (ndcX - jx)) * 0.5);
        v.vy = static_cast<float>(((p.y / p.w - jyp) - (ndcY - jy)) * -0.5);
        // exact sub-pixel position, as 1/16-px fixed point (VelocitySample holds integers; decoded by the tests)
        v.x = static_cast<uint32_t>(std::lround(px * 16));
        v.y = static_cast<uint32_t>(std::lround(py * 16));
        f.samples.push_back(v);
    }
    return f;
}

void ReprojectTests() {
    // half floats
    CHECK(HalfToFloat(0x3C00) == 1.f && HalfToFloat(0xC000) == -2.f && HalfToFloat(0) == 0.f);
    CHECK(HalfToFloat(0x3555) > 0.333f && HalfToFloat(0x3555) < 0.3334f);
    CHECK(HalfToFloat(0x0001) == std::ldexp(1.f, -24) && HalfToFloat(0x7BFF) == 65504.f);
    {  // every finite half against a straightforward reference
        int bad = 0;
        for (uint32_t h = 0; h < 0x10000; ++h) {
            const uint32_t e = (h >> 10) & 0x1F, m = h & 0x3FF;
            if (e == 31) continue;
            const float ref = (h & 0x8000 ? -1.f : 1.f) *
                              (e ? std::ldexp(static_cast<float>(m | 0x400), static_cast<int>(e) - 25)
                                 : std::ldexp(static_cast<float>(m), -24));
            const float got = HalfToFloat(static_cast<uint16_t>(h));
            bad += (got != ref || std::signbit(got) != std::signbit(ref)) ? 1 : 0;
        }
        CHECK(bad == 0);
    }
    CHECK(std::isinf(HalfToFloat(0x7C00)) && std::isnan(HalfToFloat(0x7E00)));
    CHECK(PackedUFloatToFloat(15u << 6, 6) == 1.f && PackedUFloatToFloat((16u << 5) | 16u, 5) == 3.f);
    CHECK(PackedUFloatToFloat(1, 6) == std::ldexp(1.f, -20) && PackedUFloatToFloat(0, 5) == 0.f);
    CHECK(std::isinf(PackedUFloatToFloat(31u << 6, 6)));
    // Halton as the engine indexes it
    CHECK(Halton(0, 2) == 0.0 && Halton(1, 2) == 0.5 && Halton(3, 2) == 0.75 && Near(Halton(2, 3), 2.0 / 3));

    // expected velocity reproduces the shader formula exactly (camera turning and moving)
    SynthFrame f = MakeFrame(0.00, 0.01, -0.05, 2000, 1);
    double worst = 0;
    for (auto& v : f.samples) {
        const double px = v.x / 16.0, py = v.y / 16.0;
        const auto e = ExpectedVelocity(f.snap, px, py, v.depth);
        CHECK(e.has_value());
        if (e) worst = std::max(worst, std::hypot((e->x - v.vx) * 1720, (e->y - v.vy) * 720));
    }
    CHECK(worst < 0.01);  // px

    // scoring on integer pixels, as the read-back gives them. The stored value is the shader's velocity at the pixel
    // center, which the check above showed equals ExpectedVelocity; `transform` encodes it in other conventions.
    auto scoreAs = [&](SynthFrame fr, int transform) {
        for (auto& v : fr.samples) {
            v.x /= 16, v.y /= 16;
            const auto e = ExpectedVelocity(fr.snap, v.x, v.y, v.depth);
            Vec2 st = e ? *e : Vec2{};
            if (transform == 1) st = {-st.x, -st.y};
            if (transform == 2) st = {st.x, -st.y};
            if (transform == 3) st = {st.x + (fr.snap.jxPrev - fr.snap.jx) * 0.5, st.y - (fr.snap.jyPrev - fr.snap.jy) * 0.5};
            if (transform == 4) st = {st.x * fr.snap.renderW, st.y * fr.snap.renderH};   // pixels
            if (transform == 5) st = {st.x * 2, -st.y * 2};                               // NDC delta
            if (transform == 6) st = {st.x * fr.snap.renderW / fr.snap.fullW, st.y * fr.snap.renderH / fr.snap.fullH};
            if (transform == 7) st = {0, 0};                                              // not written
            if (transform == 8) st = {st.x * 0.6, st.y * 0.6};                            // unlisted encoding
            v.vx = static_cast<float>(st.x);
            v.vy = static_cast<float>(st.y);
        }
        return ScoreVelocity(fr.snap, fr.samples);
    };
    MvReport r = scoreAs(f, 0);
    CHECK(r.samples == 2000 && r.best == MvHypothesis::RenderUv);
    CHECK(r.score[0].medianErrPx < 1e-3 && r.score[0].within025 > 0.99);
    CHECK(r.cameraMotionPx > 5.0);
    CHECK(ClassifyMv(r) == MvFrameVerdict::Decisive);
    const MvHypothesis expectBest[] = {MvHypothesis::RenderUv, MvHypothesis::Negated, MvHypothesis::YFlipped,
                                       MvHypothesis::Jittered, MvHypothesis::Pixels, MvHypothesis::Ndc,
                                       MvHypothesis::FullTextureUv, MvHypothesis::NotWritten};
    for (int t : {1, 2, 4, 5, 6, 7}) {
        const MvReport rt = scoreAs(f, t);
        CHECK(rt.best == expectBest[t] && ClassifyMv(rt) == MvFrameVerdict::Decisive);
    }
    // an encoding not on the list must not pass as the closest one
    CHECK(ClassifyMv(scoreAs(f, 8)) == MvFrameVerdict::PoorFit);
    {  // native scale: full-texture UV predicts exactly the same, so it is no rival (and is reported as untested)
        SynthFrame nat = f;
        nat.snap.fullW = nat.snap.renderW, nat.snap.fullH = nat.snap.renderH;
        const MvReport rn = scoreAs(nat, 0);
        CHECK(ClassifyMv(rn) == MvFrameVerdict::Decisive && !Distinguishes(rn, MvHypothesis::FullTextureUv));
        CHECK(Distinguishes(rn, MvHypothesis::Negated));
    }
    {  // slow level turn: Y up is indistinguishable, the frame still decides the rest
        const MvReport ry = scoreAs(MakeFrame(0.0, 0.003, 0.0, 2000, 6), 0);
        CHECK(ry.cameraMotionPx > 1.0 && ClassifyMv(ry) == MvFrameVerdict::Decisive);
        CHECK(!Distinguishes(ry, MvHypothesis::YFlipped) && Distinguishes(ry, MvHypothesis::Negated));
    }
    {  // the sign fix of the homogeneous world point: -invVP is the same projective inverse
        SynthFrame neg = f;
        for (float& m : neg.snap.invVP.m) m = -m;
        int same = 0;
        for (size_t i = 0; i < 200; ++i) {
            const auto& v = f.samples[i];
            const auto a = ExpectedVelocity(f.snap, v.x / 16.0, v.y / 16.0, v.depth);
            const auto b = ExpectedVelocity(neg.snap, v.x / 16.0, v.y / 16.0, v.depth);
            same += (a && b && Near(a->x, b->x, 1e-9) && Near(a->y, b->y, 1e-9)) ? 1 : 0;
        }
        CHECK(same == 200);
    }
    // camera motion below 1 px: no verdict
    CHECK(ClassifyMv(scoreAs(MakeFrame(0.0, 0.0, 0.0, 500, 5), 0)) == MvFrameVerdict::Still);
    // the jitter difference is visible even with a static camera
    SynthFrame still = MakeFrame(0.0, 0.0, 0.0, 2000, 2);
    CHECK(scoreAs(still, 3).best == MvHypothesis::Jittered);
    CHECK(scoreAs(still, 0).best == MvHypothesis::RenderUv);
    CHECK(CameraStatic(still.snap) && !CameraStatic(f.snap));
    CHECK(!DescribeMvReport(r).empty());

    // jitter checks and NGX conversion
    const JitterChecks jc = CheckJitter(f.snap);
    CHECK(jc.halton && jc.projAJittered && jc.projBClean);
    ViewSnapshot bad = f.snap;
    bad.projA.m[2] = -bad.projA.m[2];
    CHECK(!CheckJitter(bad).projAJittered);
    const Vec2 fj = UpscalerJitterPx(f.snap);  // index 3: (h2 - 0.5, 0.5 - h3) = (0.25, 0.5 - 1/9)
    CHECK(Near(fj.x, 0.25, 1e-4) && Near(fj.y, 0.5 - 1.0 / 9, 1e-4));
    ViewSnapshot smaller = f.snap;  // jitter computed for the global size, scene drawn at half of it
    smaller.renderW /= 2, smaller.renderH /= 2;
    const Vec2 fj2 = UpscalerJitterPx(smaller);
    CHECK(Near(fj2.x, 0.125, 1e-4) && Near(fj2.y, (0.5 - 1.0 / 9) / 2, 1e-4));
    CHECK(CheckJitter(smaller).halton);  // the Halton check uses the size the engine divides by
    ViewSnapshot wide = f.snap;  // Phase 4 widens the engine's phase mask: the check must use the live one
    wide.jitterCounter = 12;     // (12 - 1) & 7 = 3, the phase the frame used
    CHECK(CheckJitter(wide).halton);
    wide.jitterMask = 31;  // 32 phases: phase 11
    CHECK(!CheckJitter(wide).halton);

    // per-axis jitter verdicts
    CHECK(ClassifyAxisShift(0.31, 0.3) == AxisVerdict::Matches && ClassifyAxisShift(-0.28, 0.3) == AxisVerdict::Opposite);
    CHECK(ClassifyAxisShift(0.0, 0.3) == AxisVerdict::Unclear && ClassifyAxisShift(0.1, 0.1) == AxisVerdict::TooSmall);
    CHECK(ClassifyAxisShift(-0.4, -0.45) == AxisVerdict::Matches);

    // sky with an infinite far plane (depth exactly 0) still reprojects, like a very distant point
    {
        ViewSnapshot sky = f.snap;
        const Mat4 Pinf = Projection(0.8727, 1720.0 / 720, 0.1, 0);
        sky.vpCur = MatMul(Pinf, View(0.01, 0, 1.6, -0.05));
        sky.vpPrev = MatMul(Pinf, View(0.0, 0, 1.6, 0));
        sky.invVP = Inverse(sky.vpCur);
        int ok = 0, close = 0;
        for (uint32_t y = 0; y < 720; y += 60)
            for (uint32_t x = 0; x < 1720; x += 60) {
                const auto e0 = ExpectedVelocity(sky, x, y, 0.f);
                const auto e1 = ExpectedVelocity(sky, x, y, 1e-6f);
                ok += e0 ? 1 : 0;
                if (e0 && e1 && std::hypot((e0->x - e1->x) * 1720, (e0->y - e1->y) * 720) < 0.05) ++close;
            }
        CHECK(ok == 12 * 29 && close == ok);
    }
    ViewSnapshot prev = f.snap;
    prev.jx = f.snap.jxPrev, prev.jy = f.snap.jyPrev;
    const Vec2 sh = ExpectedJitterShiftPx(prev, f.snap);  // index 2 -> 3
    CHECK(Near(sh.x, (0.75 - 0.25), 1e-4) && Near(sh.y, -((2 * (1.0 / 9) - 1) - (2 * (2.0 / 3) - 1)) / 2, 1e-4));

    // global sub-pixel shift (Lucas-Kanade) on a smooth synthetic image, with a few outliers
    const int w = 320, h = 200;
    auto img = [](double x, double y) {
        return static_cast<float>(std::sin(0.13 * x) + std::cos(0.07 * y) + 0.5 * std::sin(0.05 * (x + y)) +
                                  0.3 * std::cos(0.21 * x - 0.11 * y));
    };
    for (const Vec2 shift : {Vec2{0.37, -0.42}, Vec2{-0.8, 0.15}, Vec2{0.0, 0.0}}) {
        std::vector<float> a(w * h), b(w * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                a[y * w + x] = img(x, y);
                b[y * w + x] = img(x - shift.x, y - shift.y);  // content moved by +shift
            }
        for (int k = 0; k < 400; ++k) b[(k * 7919) % (w * h)] += 5.f;  // moving objects / particles
        const ShiftResult s = EstimateShift(a, b, w, h);
        CHECK(s.ok && Near(s.sx, shift.x, 0.02) && Near(s.sy, shift.y, 0.02));
    }
    CHECK(!EstimateShift(std::vector<float>(10), std::vector<float>(10), 5, 2).ok);
    {  // smooth sky ramp over 60% of the crop: the texture below still decides, or no estimate - never a wrong one
        std::vector<float> a(w * h), b(w * h);
        const Vec2 shift{0.3, -0.25};
        auto scene = [&](double x, double y) {
            return y < h * 0.6 ? static_cast<float>(3 + 0.0005 * (x + 0.5 * y)) : img(x, y);
        };
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                a[y * w + x] = scene(x, y);
                b[y * w + x] = scene(x - shift.x, y - shift.y);
            }
        const ShiftResult s = EstimateShift(a, b, w, h);
        CHECK(s.ok && Near(s.sx, shift.x, 0.03) && Near(s.sy, shift.y, 0.03));
        // only vertical stripes: the vertical shift is unconstrained -> no estimate
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                a[y * w + x] = static_cast<float>(std::sin(0.2 * x));
                b[y * w + x] = static_cast<float>(std::sin(0.2 * (x - shift.x)));
            }
        CHECK(!EstimateShift(a, b, w, h).ok);
    }
    {  // more than half of the crop flat (dark area clamped to one value, flat sky): still measured from the rest
        std::vector<float> a(w * h), b(w * h);
        const Vec2 shift{0.3, -0.25};
        auto scene = [&](double x, double y) { return x < w * 0.55 ? -13.f : img(x, y); };  // the flat area moves too
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                a[y * w + x] = scene(x, y);
                b[y * w + x] = scene(x - shift.x, y - shift.y);
            }
        const ShiftResult s = EstimateShift(a, b, w, h);
        CHECK(s.ok && Near(s.sx, shift.x, 0.03) && Near(s.sy, shift.y, 0.03));
    }
}

// ---------------- Phase 3: upscaler inputs ----------------
void UpscalerParamsTests() {
    // the parameters agree with the conventions validated in game (reproject's UpscalerJitterPx) on a synthetic frame
    const SynthFrame f = MakeFrame(0.0, 0.01, -0.05, 10, 3);
    const ViewSnapshot& s = f.snap;
    const UpscalerFrameParams p =
        MakeUpscalerFrameParams(s.jx, s.jy, s.renderW, s.renderH, s.projB.m[5], 0.1f, 10000.f, 7.5, true);
    const Vec2 fj = UpscalerJitterPx(s);
    CHECK(Near(p.jitterX, fj.x, 1e-5) && Near(p.jitterY, fj.y, 1e-5));
    CHECK(Near(p.jitterX, Halton(3, 2) - 0.5, 1e-4) && Near(p.jitterY, 0.5 - Halton(3, 3), 1e-4));
    CHECK(p.mvScaleX == 1720.f && p.mvScaleY == 720.f && p.renderW == 1720 && p.renderH == 720);
    CHECK(Near(p.fovY, 0.8727, 1e-4) && p.cameraNear == 0.1f && p.cameraFar == 10000.f && p.frameMs == 7.5f && p.reset);
    // implausible camera / timing values fall back to sane ones
    const UpscalerFrameParams q = MakeUpscalerFrameParams(0, 0, 100, 100, 0.f, -1.f, std::nanf(""), 0.0, false);
    CHECK(Near(q.fovY, 1.0471976, 1e-6) && q.cameraNear == 0.1f && q.cameraFar == 10000.f && Near(q.frameMs, 16.6667, 1e-3));
    CHECK(MakeUpscalerFrameParams(0, 0, 100, 100, 1e-6f, 5.f, 2.f, 1e9, false).fovY == q.fovY);  // 180 deg: rejected
    CHECK(MakeUpscalerFrameParams(0, 0, 100, 100, 1.f, 5.f, 2.f, 1e9, false).cameraFar == 10000.f);  // far <= near

    // frame checks
    UpscalerFrameCheck c;
    c.featureReady = true;
    c.featureW = c.renderW = 3440, c.featureH = c.renderH = 1440;
    const UpscalerTextureInfo rgba{3440, 1440, kFmtR16G16B16A16Float, 1, 1, true};
    c.color = rgba;
    c.history = rgba;
    c.history.shaderResource = true;
    c.velocity = {3440, 1440, kFmtR16G16Float, 1, 1, true};
    c.depth = {3440, 1440, kFmtR32G8X24Typeless, 1, 1, true};
    CHECK(CheckUpscalerFrame(c) == UpscalerSkip::None);
    auto with = [&](auto change) {
        UpscalerFrameCheck x = c;
        change(x);
        return CheckUpscalerFrame(x);
    };
    CHECK(with([](UpscalerFrameCheck& x) { x.featureReady = false; }) == UpscalerSkip::NoFeature);
    CHECK(with([](UpscalerFrameCheck& x) { x.renderW = 1720; }) == UpscalerSkip::NotNativeScale);
    CHECK(with([](UpscalerFrameCheck& x) {
              x.renderW = x.history.width = 2560;
              x.renderH = x.history.height = 1080;
          }) == UpscalerSkip::SizeChanged);
    CHECK(with([](UpscalerFrameCheck& x) { x.history.format = 26; }) == UpscalerSkip::HistoryFormat);  // R11G11B10
    CHECK(with([](UpscalerFrameCheck& x) { x.history.mips = 2; }) == UpscalerSkip::HistoryFormat);
    CHECK(with([](UpscalerFrameCheck& x) { x.color.samples = 4; }) == UpscalerSkip::ColorFormat);
    CHECK(with([](UpscalerFrameCheck& x) { x.color.width = 1000; }) == UpscalerSkip::ColorFormat);
    CHECK(with([](UpscalerFrameCheck& x) { x.velocity.shaderResource = false; }) == UpscalerSkip::VelocityFormat);
    CHECK(with([](UpscalerFrameCheck& x) { x.depth.format = 20; }) == UpscalerSkip::DepthFormat);  // typed D32S8
    // Phase 4: below native scale only with upscaling available, within 1/4..1, and with an output-sized LDR
    CHECK(with([](UpscalerFrameCheck& x) { x.renderW = 1720; }) == UpscalerSkip::NotNativeScale);
    c.upscaleAllowed = true;
    c.ldr = {3440, 1440, 28, 1, 1, true};
    CHECK(with([](UpscalerFrameCheck& x) { x.renderW = 1720, x.renderH = 720; }) == UpscalerSkip::None);
    CHECK(with([](UpscalerFrameCheck& x) { x.renderW = 1146, x.renderH = 480; }) == UpscalerSkip::None);
    CHECK(with([](UpscalerFrameCheck& x) { x.renderW = 800, x.renderH = 720; }) == UpscalerSkip::ScaleOutOfRange);
    CHECK(with([](UpscalerFrameCheck& x) { x.renderW = 3441; }) == UpscalerSkip::ScaleOutOfRange);
    CHECK(with([](UpscalerFrameCheck& x) {
              x.renderW = 1720, x.renderH = 720;
              x.ldr.width = 1720;
          }) == UpscalerSkip::PostSizeMismatch);
    // native: the LDR is not used
    CHECK(with([](UpscalerFrameCheck& x) { x.ldr.width = 1720; }) == UpscalerSkip::None);

    // quality modes: the engine's truncation lands on FFX's render size on both axes, with the smallest such scale
    CHECK(ComputeModeTarget(UpscalerMode::NativeAA, 3440, 1440).scale == 1.f);
    struct Expect { UpscalerMode m; uint32_t w, h, rw, rh; };
    const Expect cases[] = {
        {UpscalerMode::Quality, 3440, 1440, 2293, 960},       {UpscalerMode::Balanced, 3440, 1440, 2023, 847},
        {UpscalerMode::Performance, 3440, 1440, 1720, 720},   {UpscalerMode::UltraPerformance, 3440, 1440, 1146, 480},
        {UpscalerMode::Quality, 2560, 1440, 1706, 960},       {UpscalerMode::Balanced, 2560, 1440, 1505, 847},
        {UpscalerMode::UltraPerformance, 2560, 1440, 853, 480}, {UpscalerMode::Quality, 1920, 1080, 1280, 720},
        {UpscalerMode::Balanced, 1920, 1080, 1129, 635},      {UpscalerMode::UltraPerformance, 3840, 2160, 1280, 720},
    };
    for (const Expect& e : cases) {
        const ModeTarget t = ComputeModeTarget(e.m, e.w, e.h);
        CHECK(t.renderW == e.rw && t.renderH == e.rh);
        CHECK(EngineRenderSize(e.w, t.scale) == e.rw && EngineRenderSize(e.h, t.scale) == e.rh);
        const float below = std::nextafter(t.scale, 0.f);
        CHECK(EngineRenderSize(e.w, below) < e.rw || EngineRenderSize(e.h, below) < e.rh);
        CHECK(t.scale < 1.f);
    }
    CHECK(NextUpscalerMode(UpscalerMode::UltraPerformance) == UpscalerMode::NativeAA &&
          NextUpscalerMode(UpscalerMode::NativeAA) == UpscalerMode::Quality);
    CHECK(ParseUpscalerMode(L"Balanced") == UpscalerMode::Balanced &&
          ParseUpscalerMode(L"nativeaa") == UpscalerMode::NativeAA);
    CHECK(!ParseUpscalerMode(L"Ultra") && !ParseUpscalerMode(L""));
    CHECK(ParseUpscalerMode(L"Native AA") == UpscalerMode::NativeAA &&
          ParseUpscalerMode(L"Ultra Performance") == UpscalerMode::UltraPerformance);
    CHECK(std::string(UpscalerModeName(UpscalerMode::UltraPerformance)) == "Ultra Performance");

    // jitter phases: ceil(8 * ratio^2) rounded up to a power of two, at most 128 (imm8 is sign-extended)
    CHECK(JitterMaskForScale(1.f) == 7 && JitterMaskForScale(0.f) == 7);
    CHECK(JitterMaskForScale(0.9f) == 15);
    for (UpscalerMode m : {UpscalerMode::Quality, UpscalerMode::Balanced, UpscalerMode::Performance})
        CHECK(JitterMaskForScale(ComputeModeTarget(m, 3440, 1440).scale) == 31);
    CHECK(JitterMaskForScale(ComputeModeTarget(UpscalerMode::UltraPerformance, 3440, 1440).scale) == 127);
    CHECK(JitterMaskForScale(0.25f) == 127);

    // Phase 5: CellLine multiplier (engine formula), outline factor, mip bias
    CHECK(Near(CellLineTaaMultiplier(3440, 1440), 1.0, 1e-6));
    CHECK(Near(CellLineTaaMultiplier(1920, 1080), 1.15, 1e-6));
    CHECK(Near(CellLineTaaMultiplier(2293, 960), 1.0 + 0.15 * (1 - (2293 / 1920.0 - 1) * 4), 1e-5));  // ~1.033
    CHECK(Near(CellLineTaaMultiplier(1146, 480), 1.15, 1e-6));
    CHECK(OutlineThicknessFactor(1.f, 0.15f) == 1.f && OutlineThicknessFactor(0.5f, 0.f) == 1.f);
    CHECK(Near(OutlineThicknessFactor(0.5f, 0.15f), 0.85, 1e-6));
    CHECK(Near(OutlineThicknessFactor(1.f / 3, 0.15f), 0.7, 1e-5));
    CHECK(OutlineThicknessFactor(0.25f, 0.6f) == 0.35f);  // floor
    CHECK(Near(OutlineThicknessFactor(1.f / 3, 0.25f), 0.5, 1e-5));
    CHECK(Near(MipBiasFor(0.5f, 3.f), 2.0) && MipBiasFor(1.f, 9.f) == 4.f);
    CHECK(MipBiasFor(1.f, 0.f) == 0.f && Near(MipBiasFor(0.5f, 0.f), -1.0));
    CHECK(Near(MipBiasFor(0.5f, -1.f), -2.0) && MipBiasFor(0.25f, -1.5f) == -3.f && MipBiasFor(0.f, -1.f) == 0.f);
    CHECK(Near(MipBiasFor(ComputeModeTarget(UpscalerMode::Quality, 3440, 1440).scale, 0.f), std::log2(2.0 / 3), 1e-4));
}

// The HUD's pure part: font, texts, layout, pixels, placement, the startup panel.
void HudRasterTests() {
    using namespace opwsu::hud;
    // font: every printable character has its own glyph, the space none; anything else draws as '?'
    CHECK(std::all_of(Glyph(' '), Glyph(' ') + 8, [](uint8_t b) { return b == 0; }));
    for (char c = 0x21; c <= 0x7E; ++c) {
        const uint8_t* g = Glyph(c);
        CHECK(std::any_of(g, g + 8, [](uint8_t b) { return b != 0; }));
        for (char d = 0x20; d < c; ++d) CHECK(std::memcmp(g, Glyph(d), 8) != 0);
    }
    CHECK(Glyph('\x01') == Glyph('?') && Glyph(static_cast<char>(0xE9)) == Glyph('?') && Glyph('\x7F') == Glyph('?'));
    CHECK(Glyph('A')[0] == 0x0C && Glyph('A')[7] == 0);

    // state colours and the toast layout
    CHECK(ToneOfState("ON") == Tone::On && ToneOfState("OFF") == Tone::Off && ToneOfState("unavailable") == Tone::Dim);
    CHECK(ToneOfState("") == Tone::Dim && ToneOfState("Balanced") == Tone::Value && ToneOfState("running") == Tone::Value);
    {
        // "Upscaler: ON (F10)": label + ": ", the state in its colour, then the key dim
        const Layout t = LayoutToast({"Upscaler", "ON", "F10"});
        CHECK(t.w == 2 * kToastPad + 18 * kGlyph && t.h == 2 * kToastPad + kGlyph);
        CHECK(t.runs.size() == 3 && t.runs[0].text == "Upscaler: " && t.runs[1].text == "ON" &&
              t.runs[1].tone == Tone::On && t.runs[1].x == kToastPad + 10 * kGlyph && t.runs[2].text == " (F10)" &&
              t.runs[2].tone == Tone::Dim);
        const Layout m = LayoutToast({"Upscaler mode", "Balanced", "F11"});
        CHECK(m.runs.size() == 3 && m.runs[0].text == "Upscaler mode: " && m.runs[1].text == "Balanced" &&
              m.runs[1].tone == Tone::Value && m.runs[2].text == " (F11)");
        // no key: no " (key)" run
        const Layout n = LayoutToast({"Variable timestep", "OFF", ""});
        CHECK(n.runs.size() == 2 && n.runs[0].text == "Variable timestep: " && n.runs[1].text == "OFF" &&
              n.w == 2 * kToastPad + 22 * kGlyph);
    }

    // panel layout: columns aligned across sections, the hint right-aligned, sizes in units
    PanelModel m;
    m.title = "OPWS mods";
    m.hint = "Home: hide";
    m.sections = {{"OPWSUpscale 1.0.0", {{"F10", "Upscaler", "ON"}, {"F11", "Upscaler mode", "Quality"}}},
                  {"OPWSFix 1.0.0", {{"F4", "Mouse camera", "OFF"}}}};
    m.footer = "Insert: OptiScaler menu";
    const Layout p = LayoutPanel(m);
    // keys 3 chars, labels 13: label column at 6+8+24+16 = 54, state column at 54+104+16 = 174; widest row "Quality"
    CHECK(p.w == 174 + 7 * kGlyph + kPad && p.w == 236);
    // title 6, sections at 22 and 60 (header + rows of 11), footer at 87: 87 + 8 + 6
    CHECK(p.h == 101);
    const auto run = [&](const char* text) -> const Run* {
        for (const Run& r : p.runs)
            if (r.text == text) return &r;
        return nullptr;
    };
    CHECK(run("OPWS mods") && run("OPWS mods")->x == kPad && run("OPWS mods")->y == kPad);
    CHECK(run("Home: hide") && run("Home: hide")->x == 236 - kPad - 80 && run("Home: hide")->tone == Tone::Dim);
    CHECK(run("OPWSUpscale 1.0.0") && run("OPWSUpscale 1.0.0")->y == 22 && run("OPWSUpscale 1.0.0")->tone == Tone::Accent);
    CHECK(run("F10") && run("F10")->x == kPad + kIndent && run("F10")->y == 33);
    CHECK(run("Mouse camera") && run("Mouse camera")->x == 54 && run("Mouse camera")->y == 71);
    CHECK(run("Upscaler mode") && run("Upscaler mode")->x == 54 && run("Quality")->x == 174 &&
          run("Quality")->tone == Tone::Value);
    CHECK(run("ON")->tone == Tone::On && run("OFF")->tone == Tone::Off && run("OFF")->x == 174);
    CHECK(run("Insert: OptiScaler menu") && run("Insert: OptiScaler menu")->y == 87);
    {
        PanelModel bare;  // title only: one line
        bare.title = "OPWS mods";
        const Layout b = LayoutPanel(bare);
        CHECK(b.w == kPad * 2 + 9 * kGlyph && b.h == kPad * 2 + kGlyph && b.runs.size() == 1);
        bare.hint = "Home: hide";  // the hint widens the title line
        CHECK(LayoutPanel(bare).w == kPad * 2 + 9 * kGlyph + kColumnGap + 10 * kGlyph);
    }
    {
        // a section without rows is left out: no bare header
        PanelModel part = m;
        part.sections[0].entries.clear();
        const Layout q = LayoutPanel(part);
        bool upscaleHeader = false;
        for (const Run& r : q.runs) upscaleHeader = upscaleHeader || r.text == "OPWSUpscale 1.0.0";
        CHECK(!upscaleHeader && q.runs.size() == 2 + 1 + 3 + 1);  // title, hint, OPWSFix header and row, footer
        // title 6, the OPWSFix section at 22 (header + 1 row), footer at 49: 49 + 8 + 6
        CHECK(q.h == 63 && q.runs[2].text == "OPWSFix 1.0.0" && q.runs[2].y == 22 && q.runs.back().y == 49);
        // no section has a row: one dim line instead of the headers
        part.sections[1].entries.clear();
        const Layout e = LayoutPanel(part);
        CHECK(e.runs.size() == 4 && e.runs[2].text == kNoRowsNote && e.runs[2].tone == Tone::Dim && e.runs[2].y == 22);
        CHECK(e.h == 52 && e.runs[3].y == 38 && e.w == kPad * 2 + static_cast<int>(std::strlen(kNoRowsNote)) * kGlyph);
    }

    // pixels: opaque, border in the accent colour, glyph pixels at scale x scale, BGRA swizzled on the CPU
    CHECK(PackPixel({1, 2, 3}, false) == 0xFF030201u && PackPixel({1, 2, 3}, true) == 0xFF010203u);
    Image rgba, bgra;
    Rasterize(p, 3, false, &rgba);
    Rasterize(p, 3, true, &bgra);
    CHECK(rgba.w == 708 && rgba.h == 303 && rgba.px.size() == 708u * 303u && bgra.px.size() == rgba.px.size());
    const auto at = [](const Image& img, int x, int y) { return img.px[static_cast<size_t>(y) * img.w + x]; };
    const Rgb accent = ColorOf(Tone::Accent), text = ColorOf(Tone::Text);
    CHECK(at(rgba, 0, 0) == PackPixel(accent, false) && at(rgba, 707, 302) == PackPixel(accent, false));
    CHECK(at(rgba, 2, 150) == PackPixel(accent, false) && at(rgba, 3, 150) == PackPixel(kBackground, false));
    // 'O' of the title at unit (6, 6): its top row 0x1C sets columns 2-4 -> units (8..10, 6)
    CHECK(at(rgba, 8 * 3, 6 * 3) == PackPixel(text, false) && at(rgba, 10 * 3 + 2, 6 * 3 + 2) == PackPixel(text, false));
    CHECK(at(rgba, 7 * 3 + 2, 6 * 3) == PackPixel(kBackground, false) && at(rgba, 11 * 3, 6 * 3) == PackPixel(kBackground, false));
    bool swizzled = true;
    for (size_t i = 0; i < rgba.px.size(); ++i) {
        const uint32_t a = rgba.px[i], b = bgra.px[i];
        swizzled = swizzled && (a >> 24) == 0xFF && (b >> 24) == 0xFF && (a & 0xFF) == (b >> 16 & 0xFF) &&
                   (a >> 16 & 0xFF) == (b & 0xFF) && (a & 0xFF00) == (b & 0xFF00);
    }
    CHECK(swizzled);
    {
        Image one;
        Rasterize(p, 0, false, &one);  // scale clamped to 1..4
        CHECK(one.w == 236 && one.h == 101);
        Rasterize(p, 9, false, &one);
        CHECK(one.w == 236 * 4);
    }

    // scale from the back buffer height
    CHECK(AutoScale(0) == 1 && AutoScale(480) == 1 && AutoScale(720) == 1 && AutoScale(1080) == 2);
    CHECK(AutoScale(1440) == 3 && AutoScale(1600) == 3 && AutoScale(2160) == 4 && AutoScale(4320) == 4);
    CHECK(ResolveScale(0, 1440) == 3 && ResolveScale(2, 1440) == 2 && ResolveScale(4, 480) == 4 &&
          ResolveScale(9, 1080) == 2);

    // corners: the panel at the margin, the toast below it (top) or above it (bottom), alone at the margin
    {
        const Placement tl = Place(Corner::TopLeft, 3440, 1440, 3, 684, 303, 300, 54);
        CHECK(tl.panel == (Rect{36, 36, 684, 303}) && tl.toast == (Rect{36, 36 + 303 + 18, 300, 54}));
        const Placement tr = Place(Corner::TopRight, 3440, 1440, 3, 684, 303, 300, 54);
        CHECK(tr.panel == (Rect{3440 - 36 - 684, 36, 684, 303}) && tr.toast.x == 3440 - 36 - 300 && tr.toast.y == 357);
        const Placement bl = Place(Corner::BottomLeft, 3440, 1440, 3, 684, 303, 300, 54);
        CHECK(bl.panel == (Rect{36, 1440 - 36 - 303, 684, 303}) && bl.toast == (Rect{36, 1101 - 18 - 54, 300, 54}));
        const Placement br = Place(Corner::BottomRight, 1920, 1080, 2, 0, 0, 300, 36);
        CHECK(br.panel.w == 0 && br.toast == (Rect{1920 - 24 - 300, 1080 - 24 - 36, 300, 36}));
        const Placement t = Place(Corner::TopLeft, 1920, 1080, 2, 0, 0, 300, 36);
        CHECK(t.panel.w == 0 && t.toast == (Rect{24, 24, 300, 36}));
        CHECK(Place(Corner::TopLeft, 1920, 1080, 2, 400, 200, 0, 0).toast.w == 0);
    }
    // clipped to small back buffers
    CHECK(ClipToBackBuffer({36, 36, 684, 303}, 3440, 1440) == (CopyBox{36, 36, 0, 0, 684, 303}));
    CHECK(ClipToBackBuffer({36, 36, 684, 303}, 400, 200) == (CopyBox{36, 36, 0, 0, 364, 164}));
    CHECK(ClipToBackBuffer({-10, -5, 50, 50}, 100, 100) == (CopyBox{0, 0, 10, 5, 40, 45}));
    {
        const Placement narrow = Place(Corner::TopRight, 300, 200, 3, 684, 303, 0, 0);  // wider than the screen
        CHECK(ClipToBackBuffer(narrow.panel, 300, 200) == (CopyBox{0, 36, 420, 0, 264, 164}));
    }
    CHECK(ClipToBackBuffer({400, 10, 50, 50}, 400, 300).w == 0 && ClipToBackBuffer({0, 0, 0, 10}, 400, 300).w == 0);
    CHECK(ClipToBackBuffer({-60, 0, 50, 50}, 400, 300).w == 0 && ClipToBackBuffer({10, 10, 50, 50}, 0, 0).w == 0);

    // corner names
    CHECK(ParseCorner("TopLeft") == Corner::TopLeft && ParseCorner("topright") == Corner::TopRight);
    CHECK(ParseCorner("Bottom Left") == Corner::BottomLeft && ParseCorner("BOTTOMRIGHT") == Corner::BottomRight);
    CHECK(!ParseCorner("Center") && !ParseCorner("") && !ParseCorner("Top"));
    for (int i = 0; i < 4; ++i) CHECK(ParseCorner(CornerName(static_cast<Corner>(i))) == static_cast<Corner>(i));

    // startup panel: after the first scene, 10 s of focused time; the key hides it for good or shows it
    {
        PanelVisibility v(10'000'000);
        CHECK(!v.Counting() && !v.Update(1'000'000, true));  // boot logos: no scene yet
        v.SceneRendered();
        CHECK(v.Counting() && v.Update(16'000, true));
        for (int i = 0; i < 100; ++i) CHECK(v.Update(16'000, false));  // no focus: not counted
        for (int i = 0; i < 90; ++i) v.Update(5'000'000, true);       // hitches count 0.1 s each: 9 s in all
        CHECK(v.Visible() && v.Counting());
        for (int i = 0; i < 9; ++i) v.Update(100'000, true);
        CHECK(v.Visible());
        CHECK(!v.Update(100'000, true) && !v.Counting());  // 10 s
        v.SceneRendered();                                  // later scenes do not restart it
        CHECK(!v.Update(16'000, true));
        v.ShowKeyPressed();
        CHECK(v.Visible() && v.Update(100'000'000, true));  // shown by the key: until the key again
        v.ShowKeyPressed();
        CHECK(!v.Visible());
    }
    {
        PanelVisibility v(10'000'000);
        v.SceneRendered();
        CHECK(v.Update(16'000, true));
        v.ShowKeyPressed();  // during the startup period: hidden, the period ends
        CHECK(!v.Visible() && !v.Counting() && !v.Update(16'000, true));
    }
    {
        PanelVisibility v(10'000'000);
        v.ShowKeyPressed();  // before any scene: shown now, no startup period afterwards
        CHECK(v.Visible());
        v.SceneRendered();
        CHECK(!v.Counting() && v.Update(20'000'000, true));
    }
    {
        PanelVisibility v(0);  // StartupSeconds=0: no startup panel
        v.SceneRendered();
        CHECK(!v.Counting() && !v.Update(16'000, true));
    }
}

void NgxTests() {
    CHECK(ngx::Succeeded(ngx::kSuccess));
    CHECK(!ngx::Succeeded(ngx::kFail));
    CHECK(!ngx::Succeeded(0xBAD00005));  // FAIL_InvalidParameter family
    static_assert(sizeof(ngx::Handle) == 4);
    // vtable: 8 Set + 8 Get + Reset, no destructor; a class with only virtuals is one pointer
    static_assert(sizeof(ngx::Parameter) == sizeof(void*));
}

uint32_t Rva(const ImageInfo& img, const uint8_t* p) { return static_cast<uint32_t>(p - img.base); }
const uint8_t* Rel32(const uint8_t* insn, int dispOff, int len) {
    int32_t d;
    std::memcpy(&d, insn + dispOff, 4);
    return insn + len + d;
}
const uint8_t* At(const ImageInfo& img, const char* name) {
    const auto r = Resolve(img, *FindSigDef(name));
    return r.ok() ? r.address : nullptr;
}

// Base relocations inside any of `ranges` (the exe is ASLR-enabled: hashed bytes must not move); `entries` = all.
int RelocsInside(const ImageInfo& img, const std::vector<pinned::HashedRange>& ranges, int* entries) {
    int32_t lfanew;
    std::memcpy(&lfanew, img.base + 0x3C, 4);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(img.base + lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    int inside = 0;
    *entries = 0;
    if (!dir.VirtualAddress || !dir.Size) return -1;
    for (uint32_t off = 0; off + 8 <= dir.Size;) {
        const auto* blk = reinterpret_cast<const IMAGE_BASE_RELOCATION*>(img.base + dir.VirtualAddress + off);
        if (blk->SizeOfBlock < 8) break;
        const auto* e = reinterpret_cast<const uint16_t*>(blk + 1);
        for (uint32_t k = 0; k < (blk->SizeOfBlock - 8) / 2; ++k) {
            if ((e[k] >> 12) == IMAGE_REL_BASED_ABSOLUTE) continue;
            ++*entries;
            const uint32_t at = blk->VirtualAddress + (e[k] & 0xFFF);
            for (const auto& r : ranges)
                if (at + 8 > r.begin && at < r.end) ++inside;
        }
        off += blk->SizeOfBlock;
    }
    return inside;
}

// Every byte range the mod rewrites in the running image.
struct PatchSite {
    uint32_t at, len;
};
std::vector<PatchSite> ModPatchSites(const ImageInfo& img) {
    std::vector<PatchSite> sites;
    for (const auto& pr : pinned::DetailProbes()) sites.push_back({pr.site, 5});
    for (const auto& pr : pinned::CpuProbes()) sites.push_back({pr.site, 5});
    for (const auto* pr : {&pinned::kExperimentsSite, &pinned::kShadowRestoreSite, &pinned::kInstMapSite,
                           &pinned::kInstUnmapSite, &pinned::kMainWaitSite, &pinned::kAssetYieldSite,
                           &pinned::kReadbackGateSite, &pinned::kEnvPassCall, &pinned::kPrepassCall})
        sites.push_back({pr->site, 5});
    for (const uint32_t s2 : pinned::kGpuWaitSites) sites.push_back({s2, 5});
    sites.push_back({pinned::kLodCaveSite, 9});
    sites.push_back({pinned::kSceneCallRva + 3, 6});
    for (const char* n : {"cellline.upload", "sampler.rebuild_jmp", "composite.call", "dynres.call",
                          "frame.present_call", "rhi.submit_call", "rhi.wait_call", "pass.prepass_call",
                          "pass.gbuffer_call", "pass.lighting_call", "taa.jitter_mask"})
        if (const uint8_t* p = At(img, n)) sites.push_back({Rva(img, p), 6});
    return sites;
}

constexpr int kSkipped = 77;  // ctest SKIP_RETURN_CODE of signatures_vs_exe

// false: the exe is not there (the test is skipped); a file that is there but does not load still fails.
bool ExeTests(const std::wstring& path) {
    if (path.empty()) {
        std::printf("SKIP no game exe configured (set OPWS_GAME_EXE to run the signature test)\n");
        return false;
    }
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::printf("SKIP game exe not found: %ls (set OPWS_GAME_EXE to run the signature test)\n", path.c_str());
        return false;
    }
    std::string err;
    auto img = LoadImageFromDisk(path, &err);
    if (!img) {
        std::printf("FAIL cannot load exe: %s\n", err.c_str());
        ++g_failures;
        return true;
    }
    std::printf("code rva %#llx size %#zx, PE timestamp %#x\n",
                static_cast<unsigned long long>(img->code.begin - img->base), img->code.size, img->timeDateStamp);
    for (const auto& def : AllSignatures()) {
        const auto r = Resolve(*img, def);
        const bool rvaOk = r.rva() == def.knownRva;
        std::printf("%s %-20s matches=%zu rva=%#x known=%#x\n", (r.ok() && rvaOk) ? "ok  " : "FAIL", def.name,
                    r.matches, r.rva(), def.knownRva);
        CHECK(r.ok());
        CHECK(rvaOk);
    }

    const uint8_t* present = At(*img, "frame.present_call");
    const uint8_t* dynCall = At(*img, "dynres.call");
    const uint8_t* lea = At(*img, "frame.end_node_lea");
    if (present && dynCall && lea) {
        // pre-Present call: E8 -> FUN_14044F510; IDXGISwapChain::Present (call [rax+40h]) follows within 0x30 bytes;
        // WaitForSingleObject(frame done) precedes it within 0x80 bytes: the immediate context is idle there.
        CHECK(present[0] == 0xE8 && Rva(*img, Rel32(present, 1, 5)) == 0x44F510);
        CHECK(!Scan(present, 0x30, *ParsePattern("48 8B 01 FF 50 40"), 1).empty());
        const uint64_t* wait = FindImportSlot(*img, "KERNEL32.dll", "WaitForSingleObject");
        bool waitBefore = false;
        for (const uint8_t* p = present - 0x80; p < present; ++p)
            if (p[0] == 0xFF && p[1] == 0x15 && Rel32(p, 2, 6) == reinterpret_cast<const uint8_t*>(wait))
                waitBefore = true;
        CHECK(waitBefore);

        // the dynamic-resolution call reaches the controller whose entry the dynres.* signatures match
        CHECK(dynCall[0] == 0xE8);
        const uint8_t* ctrl = Rel32(dynCall, 1, 5);
        CHECK(Rva(*img, ctrl) == 0x1AD410);
        const auto pat = ParsePattern(FindSigDef("dynres.enabled")->aob);
        CHECK(!Scan(ctrl, pat->size(), *pat, 1).empty());

        // the list's last node: mov rcx,[rcx+10h]; mov rcx,[rcx]; jmp [SetEvent]
        CHECK(lea[0] == 0x48 && lea[1] == 0x8D && lea[2] == 0x0D);
        const uint8_t* node = Rel32(lea, 3, 7);
        CHECK(Rva(*img, node) == 0x456540);
        CHECK(!Scan(node, 10, *ParsePattern("48 8B 49 10 48 8B 09 48 FF 25"), 1).empty());
        CHECK(Rel32(node + 7, 3, 7) ==
              reinterpret_cast<const uint8_t*>(FindImportSlot(*img, "KERNEL32.dll", "SetEvent")));
    }
    // globals: layout facts the hooks rely on
    const uint8_t* gpuMin = At(*img, "gpu.ms_min");
    const uint8_t* gpuMax = At(*img, "gpu.ms_max");
    const uint8_t* full = At(*img, "rt.full_size");
    const uint8_t* render = At(*img, "rt.render_size");
    const uint8_t* dev = At(*img, "d3d.device");
    const uint8_t* ctx = At(*img, "d3d.context");
    CHECK(gpuMin && gpuMax && gpuMax - gpuMin == 4);
    CHECK(full && render && render - full == 0x10);
    CHECK(dev && ctx && ctx - dev == 0x10);
    // the scale read by the controller's disabled path is 1.0 (native)
    if (const uint8_t* scale = At(*img, "dynres.scale")) CHECK(Rva(*img, scale) == 0xA653A4);
    // later phases: TAA call is an E8 to FUN_1401D0D70; jitter phases: and ebx,7
    if (const uint8_t* taa = At(*img, "taa.call")) CHECK(taa[0] == 0xE8 && Rva(*img, Rel32(taa, 1, 5)) == 0x1D0D70);
    if (const uint8_t* jm = At(*img, "taa.jitter_mask")) CHECK(jm[0] == 0x83 && jm[1] == 0xE3 && jm[2] == 0x07);

    // ---- Phase 4: composite and post chain ----
    const uint8_t* const jitBlock = At(*img, "taa.jitter");
    if (const uint8_t* cc = At(*img, "composite.call")) {
        // E8 -> thunk FUN_1401B0F50 (lea rdx,[..]; jmp FUN_1401D0780), the function composite.scale matches
        CHECK(cc[0] == 0xE8 && Rva(*img, Rel32(cc, 1, 5)) == 0x1B0F50);
        const uint8_t* thunk = Rel32(cc, 1, 5);
        CHECK(thunk[0] == 0x48 && thunk[1] == 0x8D && thunk[2] == 0x15 && thunk[7] == 0xE9);
        const auto fn = Scan(img->code.begin, img->code.size, *ParsePattern(FindSigDef("composite.scale")->aob), 2);
        CHECK(fn.size() == 1);
        if (fn.size() == 1) {
            CHECK(Rel32(thunk + 7, 1, 5) == fn[0]);
            // its tail advances the TAA's previous scale: ucomiss; jp/jne; or [dirty],1; movss [prev scale],xmm1
            const auto tail = Scan(fn[0], 0x100, *ParsePattern("0F 2E C1 7A 02 74 07 80 0D ?? ?? ?? ?? 01 F3 0F 11 0D"), 2);
            CHECK(tail.size() == 1);
            if (tail.size() == 1 && jitBlock) {
                CHECK(Rel32(tail[0] + 7, 2, 7) == jitBlock + 0x29);
                CHECK(Rel32(tail[0] + 14, 4, 8) == jitBlock + 0x38);
            }
        }
    }
    if (const uint8_t* cs = At(*img, "composite.scale"); cs && jitBlock) CHECK(cs == jitBlock + 0x34);

    // ---- Phase 5 ----
    const uint8_t* recSlot = At(*img, "rec.slot");
    if (const uint8_t* cc = At(*img, "composite.call"); cc && recSlot)
        CHECK(Rel32(cc - 17, 3, 7) == recSlot);  // FUN_14051D810: mov rcx,[recorder slot] for the composite
    if (const uint8_t* taa = At(*img, "taa.call"); taa && recSlot) {
        // the TAA's rdx (r13) is the same slot: lea r13,[slot] precedes the call within the function
        bool found = false;
        for (const uint8_t* p : Scan(taa - 0x900, 0x900, *ParsePattern("4C 8D 2D ?? ?? ?? ??"), 64))
            if (Rel32(p, 3, 7) == recSlot) found = true;
        CHECK(found);
    }
    struct PassCall { const char* name; uint32_t target; };
    for (const PassCall& pc : {PassCall{"pass.prepass_call", 0x1C0D40}, PassCall{"pass.gbuffer_call", 0x1C1700},
                               PassCall{"pass.lighting_call", 0x1D38F0}, PassCall{"pass.post_call", 0x1DFC20}})
        if (const uint8_t* p = At(*img, pc.name)) CHECK(p[0] == 0xE8 && Rva(*img, Rel32(p, 1, 5)) == pc.target);
    // timing points in record order, all inside the scene recorder before/after the TAA call
    {
        const uint8_t* order[] = {At(*img, "dynres.call"), At(*img, "pass.prepass_call"), At(*img, "pass.gbuffer_call"),
                                  At(*img, "pass.lighting_call"), At(*img, "taa.call"), At(*img, "pass.post_call")};
        for (size_t i = 1; i < std::size(order); ++i) CHECK(order[i - 1] && order[i] && order[i - 1] < order[i]);
    }
    if (const uint8_t* up = At(*img, "cellline.upload")) {
        // lea r8,[CPU copy]; lea rcx,[CB object]; call FUN_14044D830 = mov rax,rdx; mov r9d,r9d; mov rdx,rcx;
        // mov rcx,[rax]; jmp FUN_1404514A0 (copies the data at record time)
        CHECK(up[0] == 0xE8 && Rva(*img, Rel32(up, 1, 5)) == 0x44D830);
        CHECK(Rva(*img, Rel32(up - 17, 3, 7)) == 0xA6B758 && Rva(*img, Rel32(up - 7, 3, 7)) == 0xA6B730);
        CHECK(!Scan(Rel32(up, 1, 5), 13, *ParsePattern("48 8B C2 45 8B C9 48 8B D1 48 8B 08 E9"), 1).empty());
        CHECK(Rva(*img, Rel32(Rel32(up, 1, 5) + 12, 1, 5)) == 0x4514A0);
        // the dirty test belongs to the same function (before the upload)
        const auto hit = Scan(img->code.begin, img->code.size, *ParsePattern(FindSigDef("cellline.dirty")->aob), 2);
        CHECK(hit.size() == 1 && hit[0] < up && up - hit[0] < 0x200);
    }
    if (const uint8_t* tail = At(*img, "taa.draw_tail")) {
        const uint8_t* drawRec = Rel32(tail + 12, 1, 5);
        const uint8_t* unbindRec = Rel32(tail + 26, 1, 5);
        CHECK(Rva(*img, drawRec) == 0x44F0D0 && Rva(*img, unbindRec) == 0x44EAE0);
        CHECK(Rva(*img, Rel32(tail, 3, 7)) == 0x76C370);
        // the recorders' node executors: lea rdx,[exec] at +0x69 / lea rcx,[exec] at +0x6A
        CHECK(drawRec[0x69] == 0x48 && drawRec[0x6A] == 0x8D && drawRec[0x6B] == 0x15);
        CHECK(unbindRec[0x6A] == 0x48 && unbindRec[0x6B] == 0x8D && unbindRec[0x6C] == 0x0D);
        const uint8_t* drawExec = Rel32(drawRec + 0x69, 3, 7);
        const uint8_t* unbindExec = Rel32(unbindRec + 0x6A, 3, 7);
        CHECK(Rva(*img, drawExec) == 0x44F940 && Rva(*img, unbindExec) == 0x44F7B0);
        // DrawIndexed(count = [+0x14], start = [+0x10], base vertex 0): jmp [vtbl+0x60]
        CHECK(!Scan(drawExec, 27,
                    *ParsePattern("48 8B D1 45 33 C9 48 8B 0D ?? ?? ?? ?? 44 8B 42 10 48 8B 01 8B 52 14 48 FF 60 60"), 1)
                   .empty());
        if (const uint8_t* taa = At(*img, "taa.call")) {  // inside the TAA pass recorder
            const uint8_t* fn = Rel32(taa, 1, 5);
            CHECK(tail > fn && tail - fn < 0x400);
        }
    }
    if (At(*img, "sampler.bank")) {
        const auto site = Scan(img->code.begin, img->code.size, *ParsePattern(FindSigDef("sampler.bank")->aob), 2);
        CHECK(site.size() == 1);
        if (const uint8_t* jmp = At(*img, "sampler.rebuild_jmp"); jmp && site.size() == 1) {
            CHECK(jmp[0] == 0xE9 && Rva(*img, Rel32(jmp, 1, 5)) == 0x4876F0);
            CHECK(Rel32(site[0] + 16, 1, 5) == Rel32(jmp, 1, 5));  // init and options menu rebuild the same bank
        }
    }

    // ---- Phase 2 layout facts ----
    const uint8_t* viewA = At(*img, "view.a");
    const uint8_t* viewB = At(*img, "view.b");
    const uint8_t* jit = At(*img, "taa.jitter");
    CHECK(viewA && viewB && viewB - viewA == 0x2B0);
    if (viewB) {
        CHECK(At(*img, "view.b_invvp") == viewB + 0x168);
        CHECK(At(*img, "view.b_camera") == viewB + 0x280);
    }
    if (jit) {  // the jitter block sits right before the render size, with its flags in between
        CHECK(render == jit + 0x2C);
        CHECK(full == jit + 0x1C);
        // the TAA init writes the reset flag (+0x29) and the jitter enable word (+0x26) in the matched block
        const uint8_t* site = img->code.begin;
        const auto hit = Scan(site, img->code.size, *ParsePattern(FindSigDef("taa.jitter")->aob), 2);
        CHECK(hit.size() == 1);
        if (hit.size() == 1) {
            CHECK(Rel32(hit[0] + 14, 2, 7) == jit + 0x29);
            CHECK(Rel32(hit[0] + 21, 3, 9) == jit + 0x26);
        }
        // the jitter generator reads the enable byte (+0x26) and the TAA pass tests the history format (+0x24) and
        // the reset flag (+0x28): cmp byte [rip+X],0 with X at those offsets
        auto refersTo = [&](const uint8_t* target) {
            for (const uint8_t* p : Scan(site, img->code.size, *ParsePattern("80 3D ?? ?? ?? ?? 00"), 4096))
                if (Rel32(p, 2, 7) == target) return true;
            return false;
        };
        CHECK(refersTo(jit + 0x24) && refersTo(jit + 0x26) && refersTo(jit + 0x28));
    }
    // TAA call: args (rdx = &recorder ptr, r8 = color, r9 = linear depth, stack: velocity cur/prev) and the
    // function prologue the hook passes through to
    if (const uint8_t* taa = At(*img, "taa.call")) {
        CHECK(!Scan(taa - 9, 9, *ParsePattern("4C 8B CF 4D 8B C6 49 8B D5"), 1).empty());
        CHECK(!Scan(Rel32(taa, 1, 5), 20, *ParsePattern("48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 48 89 4C 24 08"),
                    1).empty());
        // guarded by the AA-mode and half-gate checks of the same block
        if (const uint8_t* aa = At(*img, "taa.aa_mode")) CHECK(Rva(*img, aa) == 0xA68310);
    }
    // TAA output: the history pair sits right before its index byte; the matched prologue is the TAA call's target
    if (const uint8_t* hist = At(*img, "taa.history")) {
        CHECK(At(*img, "taa.history_idx") == hist + 0xC0);
        const auto pro = Scan(img->code.begin, img->code.size, *ParsePattern(FindSigDef("taa.history")->aob), 2);
        CHECK(pro.size() == 1);
        if (const uint8_t* taa = At(*img, "taa.call"); taa && pro.size() == 1) CHECK(Rel32(taa, 1, 5) == pro[0]);
    }
    // command buffer growth: (allocator, minBytes); the Flush wrapper calls it with cb+0x10 and size+8
    if (const uint8_t* grow = At(*img, "cmd.grow")) {
        const uint8_t* flush = Rel32(present, 1, 5);
        CHECK(!Scan(flush, 0x40, *ParsePattern("BA 18 00 00 00 48 8D 4F 10 E8"), 1).empty());
        const auto call = Scan(flush, 0x40, *ParsePattern("48 8D 4F 10 E8"), 1);
        CHECK(call.size() == 1 && Rel32(call[0] + 4, 1, 5) == grow);
    }
    // frame timing points: the wait calls WaitForSingleObject through the IAT; submit goes to the function whose
    // last node is SetEvent (frame.end_node_lea lives inside it)
    if (const uint8_t* w = At(*img, "rhi.wait_call")) {
        CHECK(w[0] == 0xFF && w[1] == 0x15);
        CHECK(Rel32(w, 2, 6) == reinterpret_cast<const uint8_t*>(FindImportSlot(*img, "KERNEL32.dll", "WaitForSingleObject")));
        CHECK(present && present > w && present - w < 0x80);
    }
    if (const uint8_t* sub = At(*img, "rhi.submit_call")) {
        CHECK(sub[0] == 0xE8 && Rva(*img, Rel32(sub, 1, 5)) == 0x455460);
        CHECK(lea && lea > Rel32(sub, 1, 5) && lea - Rel32(sub, 1, 5) < 0x100);
        CHECK(present && sub > present);
    }
    // ---- Phase 6a: pinned diagnostic locations (timing probes, experiments, engine counters) ----
    CHECK(img->timeDateStamp == pinned::kBuildTimestamp);
    for (const auto& pr : pinned::CpuProbes()) {
        const bool ok = pinned::CallMatches(*img, pr.site, pr.callee);
        if (!ok) std::printf("FAIL CPU probe %s at %#x -> %#x\n", pr.label, pr.site, pr.callee);
        CHECK(ok);
        CHECK((pr.pass >= 0 && pr.pass < cpuprof::kStampCount) || (pr.pass >= 100 && pr.pass < 100 + cpuprof::kYieldCount));
        if (pr.pass >= 100) {  // SwitchToThread through 0x46FBA0 with ecx = 0 (xor ecx,ecx right before)
            const uint8_t* q = img->base + pr.site;
            CHECK(q[-2] == 0x33 && q[-1] == 0xC9);
        }
    }
    CHECK(pinned::CallMatches(*img, pinned::kMainWaitSite.site, pinned::kMainWaitSite.callee));
    CHECK(pinned::GpuWaitBytesOk(*img) && pinned::AssetYieldBytesOk(*img));
    CHECK(std::memcmp(img->base + pinned::kSceneCallRva, pinned::kSceneCall, sizeof(pinned::kSceneCall)) == 0);
    CHECK(img->base[0x51D759] == 0x33 && img->base[0x51D75A] == 0xC9);  // Present task probe: ecx = 0 kept by the stub
    for (const auto& pr : pinned::DetailProbes()) {
        const bool ok = pinned::CallMatches(*img, pr.site, pr.callee);
        if (!ok) std::printf("FAIL probe %s at %#x -> %#x\n", pr.label, pr.site, pr.callee);
        CHECK(ok);
        CHECK(pr.pass >= 2 && pr.pass <= 4 && pr.repeats >= 1 && pr.repeats <= 4);
    }
    CHECK(pinned::CallMatches(*img, pinned::kExperimentsSite.site, pinned::kExperimentsSite.callee));
    // ---- 0.10.0 GPU queue: the readback gate at 0x4568B8 and the engine's GPU-timer ring ----
    {
        CHECK(pinned::ReadbackGateBytesOk(*img));
        // the frame's queries: End(ts1) / End(disjoint) of slot W, the Flush node, the submit; after it Begin(disjoint)
        // and End(ts0) of the next slot; the readback reads slot R (FUN_140455CD0)
        struct C { uint32_t site, callee; };
        for (const C c : {C{0x4568B8, 0x44F6E0}, C{0x4568DD, 0x455CD0}, C{0x4567AC, 0x450030}, C{0x4567BC, 0x450030},
                          C{0x456A51, 0x450030}, C{0x456A42, 0x44FFA0}, C{0x4567DD, 0x44F510}, C{0x456A0C, 0x455460}})
            CHECK(pinned::CallMatches(*img, c.site, c.callee));
        CHECK(Rva(*img, At(*img, "frame.present_call")) == 0x4567DD && Rva(*img, At(*img, "rhi.submit_call")) == 0x456A0C);
        const auto bytes = [&](uint32_t rva, std::initializer_list<uint8_t> b) {
            return std::memcmp(img->base + rva, b.begin(), b.size()) == 0;
        };
        CHECK(bytes(0x456A3A, {0x48, 0x8D, 0x53, 0x10}) && bytes(0x456A3E, {0xC6, 0x43, 0x28, 0x00}));  // slot W reused
        // every skip branch lands on the same path (event reset, take the list, submit); the ring-full spin ends in
        // the gate's call
        CHECK(Rva(*img, Rel32(img->base + 0x4568BF, 2, 6)) == 0x4569DF);
        CHECK(Rva(*img, Rel32(img->base + 0x45680C, 2, 6)) == 0x4569DF);
        CHECK(Rva(*img, Rel32(img->base + 0x456825, 2, 6)) == 0x4569DF);
        CHECK(0x45685C + img->base[0x45685B] == 0x456893 && 0x45683A + img->base[0x456839] == 0x456899);
        CHECK(bytes(0x456893, {0x8B, 0x0D}) && 0x456893 + 6 == 0x456899);  // mov ecx,[R], then the gate's setup
        // the skip byte: tested at 0x456805, cleared every frame at 0x456AB9
        CHECK(bytes(0x456805, {0x80, 0x3D}) && img->base[0x45680B] == 0 && Rva(*img, Rel32(img->base + 0x456805, 2, 7)) == 0x726940);
        CHECK(bytes(0x456AB9, {0xC6, 0x05}) && img->base[0x456ABF] == 0 && Rva(*img, Rel32(img->base + 0x456AB9, 2, 7)) == 0x726940);
        // ring geometry: 16 slots of 0x30 bytes at 0x14077D200 (eh-vector-ctor), the recorder slot right after them
        CHECK(bytes(0x1A41D4, {0xBA, 0x30, 0x00, 0x00, 0x00}) && bytes(0x1A41F3, {0x44, 0x8D, 0x42, 0xE0}));
        CHECK(bytes(0x1A41EC, {0x48, 0x8D, 0x0D}) && Rva(*img, Rel32(img->base + 0x1A41EC, 3, 7)) == 0x77D200);
        CHECK(0x77D200 + pinned::kRingSlots * pinned::kRingStride == 0x77D500 && Rva(*img, At(*img, "rec.slot")) == 0x77D500);
        // query types of a slot (FUN_1404541B0 with the engine's type 0/0/1 -> D3D11 TIMESTAMP, TIMESTAMP, DISJOINT)
        CHECK(bytes(0x456460, {0x48, 0x8D, 0x4B, 0xF0, 0x33, 0xD2, 0xE8}) && bytes(0x45646B, {0x48, 0x8D, 0x4B, 0xF8, 0x33, 0xD2, 0xE8}));
        CHECK(bytes(0x456476, {0xBA, 0x01, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xCB, 0xE8}));
        for (const uint32_t c : {0x456466u, 0x456471u, 0x45647Eu}) CHECK(pinned::CallMatches(*img, c, 0x4541B0));
        CHECK(bytes(0x4541C9, {0xC7, 0x44, 0x24, 0x20, D3D11_QUERY_TIMESTAMP}) &&
              bytes(0x4541D6, {0xC7, 0x44, 0x24, 0x24, D3D11_QUERY_TIMESTAMP_DISJOINT}) &&
              bytes(0x4541DE, {0xC7, 0x44, 0x24, 0x28, D3D11_QUERY_OCCLUSION}));
        // the gate replaces exactly one CPU timeline probe (its stamp is the same); no other pinned site is there
        int owned = 0;
        for (const auto& pr : pinned::CpuProbes())
            if (pr.site == pinned::kReadbackGateSite.site) {
                ++owned;
                CHECK(pr.pass == cpuprof::kRReadbackStart);
            }
        CHECK(owned == 1);
        for (const auto& pr : pinned::DetailProbes()) CHECK(pr.site != pinned::kReadbackGateSite.site);
        for (const auto* pr : {&pinned::kExperimentsSite, &pinned::kShadowRestoreSite, &pinned::kInstMapSite,
                               &pinned::kInstUnmapSite, &pinned::kMainWaitSite, &pinned::kAssetYieldSite})
            CHECK(pr->site != pinned::kReadbackGateSite.site);
        for (const uint32_t s : pinned::kGpuWaitSites) CHECK(s != pinned::kReadbackGateSite.site);
        // install order: with the CPU savings' three calls already redirected (as at run time), the gate's check
        // still passes (the GPU-timer wait's own check no longer does)
        uint8_t saved[3][5];
        for (int i = 0; i < 3; ++i) {
            uint8_t* p = img->base + pinned::kGpuWaitSites[i];
            std::memcpy(saved[i], p, 5);
            const int32_t disp = 0x1000;  // anywhere else: the near page's jump
            std::memcpy(p + 1, &disp, 4);
        }
        CHECK(!pinned::GpuWaitBytesOk(*img) && pinned::ReadbackGateBytesOk(*img));
        for (int i = 0; i < 3; ++i) std::memcpy(img->base + pinned::kGpuWaitSites[i], saved[i], 5);
        CHECK(pinned::GpuWaitBytesOk(*img));
        // a different byte anywhere it relies on: no gate
        img->base[0x4568C0] ^= 1;  // je -> jne after the call
        CHECK(!pinned::ReadbackGateBytesOk(*img));
        img->base[0x4568C0] ^= 1;
        img->base[0x456897] ^= 1;  // the ring-full exit's reload of R (disp32)
        CHECK(!pinned::ReadbackGateBytesOk(*img));
        img->base[0x456897] ^= 1;
        CHECK(pinned::ReadbackGateBytesOk(*img));
    }
    // ---- 0.10.0 upscaler in-place output: the post-chain call and everything that receives its object ----
    {
        const auto bytes = [&](uint32_t rva, std::initializer_list<uint8_t> b) {
            return std::memcmp(img->base + rva, b.begin(), b.size()) == 0;
        };
        CHECK(pinned::PostInputBytesOk(*img) && pinned::PostConsumersOk(*img));
        CHECK(Rva(*img, At(*img, "pass.post_call")) == pinned::kPostInputSite.site);
        CHECK(pinned::Address(*img, "post.history") == At(*img, "taa.history") &&
              pinned::Address(*img, "post.history_idx") == At(*img, "taa.history_idx"));
        // AA mode 2 only (other modes: jne 0x1AFD0D, r9 = r14 as it was); the half gate skips just the TAA call
        // (jne 0x1AFCF4: the post chain still runs, with the same history[idx])
        CHECK(bytes(0x1AFCA7, {0x83, 0x3D}) && img->base[0x1AFCAD] == 2 &&
              Rel32(img->base + 0x1AFCA7, 2, 7) == At(*img, "taa.aa_mode"));
        CHECK(img->base[0x1AFCAE] == 0x75 && 0x1AFCB0 + img->base[0x1AFCAF] == 0x1AFD0D);
        CHECK(bytes(0x1AFCD3, {0x80, 0x3D}) && img->base[0x1AFCD9] == 0 &&
              Rel32(img->base + 0x1AFCD3, 2, 7) == At(*img, "taa.half_gate"));
        CHECK(img->base[0x1AFCDA] == 0x75 && 0x1AFCDC + img->base[0x1AFCDB] == 0x1AFCF4);
        // the TAA call inside the hashed block: only its rel32 (the TAA hook's patch) is left out
        CHECK(Rva(*img, At(*img, "taa.call")) == 0x1AFCEF && pinned::kPostCallBlock.skipBegin == 0x1AFCF0 &&
              pinned::kPostCallBlock.skipEnd == 0x1AFCF4);
        // r14 = history + idx * 0x60; mov r9,r14; mov rdx,r13; call FUN_1401DFC20
        CHECK(bytes(0x1AFCF4, {0x0F, 0xB6, 0x05}) && bytes(0x1AFCFB, {0x4C, 0x8D, 0x34, 0x40, 0x49, 0xC1, 0xE6, 0x05}) &&
              bytes(0x1AFD03, {0x48, 0x8D, 0x05}) &&
              bytes(0x1AFD0A, {0x4C, 0x03, 0xF0, 0x4D, 0x8B, 0xCE, 0x49, 0x8B, 0xD5}));
        CHECK(pinned::CallMatches(*img, 0x1AFD13, 0x1DFC20));
        static_assert(pinned::kPostInputSite.site == 0x1AFD13 && pinned::kPostInputSite.callee == 0x1DFC20);
        // the chain keeps the object in rbp and passes it on (r8) to the exposure pass, the next pass and two binds
        CHECK(bytes(0x1DFC4C, {0x49, 0x8B, 0xE9}));
        CHECK(bytes(0x1DFF90, {0x4C, 0x8B, 0xC5, 0x48, 0x8B, 0xD3}) && pinned::CallMatches(*img, 0x1DFF96, 0x1DF6D0));
        CHECK(bytes(0x1E001A, {0x4C, 0x8B, 0xC5, 0x48, 0x8B, 0xD3}) && pinned::CallMatches(*img, 0x1E0020, 0x1E04A0));
        for (const uint32_t at : {0x1E0350u, 0x1E03BFu})
            CHECK(bytes(at, {0x4C, 0x8B, 0xC5, 0x33, 0xD2}) && pinned::CallMatches(*img, at + 5, 0x450AB0));
        CHECK(bytes(0x1DF85E, {0x4D, 0x8B, 0xC6, 0x33, 0xD2}) && pinned::CallMatches(*img, 0x1DF863, 0x450AB0));
        CHECK(bytes(0x1E0547, {0x4C, 0x8B, 0xC3, 0x33, 0xD2}) && pinned::CallMatches(*img, 0x1E054C, 0x450AB0));
        CHECK(bytes(0x1E05AB, {0xBB, 0x05, 0x00, 0x00, 0x00}));  // FUN_1401E04A0 overwrites rbx (the object)
        // the bind recorder reads only [r8+18h] and copies the SRV pointer into the node and its cache
        CHECK(bytes(0x450AB9, {0x49, 0x8B, 0x40, 0x18}) && bytes(0x450B37, {0x48, 0x8B, 0x43, 0x18}) &&
              bytes(0x450B45, {0x48, 0x89, 0x41, 0x18}) &&
              bytes(0x450B53, {0x48, 0x8B, 0x43, 0x18, 0x49, 0x89, 0x86, 0xF0, 0x01, 0x00, 0x00}));
        // each hashed function range ends with its ret
        CHECK(img->base[0x1E0428] == 0xC3 && img->base[0x1DFC14] == 0xC3 && img->base[0x450B66] == 0xC3);
        // how the history objects are made (documentation; a game update or a future change shows up here): TAA init
        // calls FUN_14044AE60(obj, fmt 6 or 0x16, w, h, 2 = SRV|RT, ...) twice; the format table maps 6 -> RGBA16F,
        // 0x16 -> R11G11B10 (0xF -> RGBA8, AA mode 1); resize and AA-mode change release both (vtbl+8) and re-init
        CHECK(pinned::CallMatches(*img, 0x1CFA3C, 0x44AE60));
        CHECK(bytes(0x1CF9FD, {0x41, 0xBE, 0x06, 0x00, 0x00, 0x00}) && bytes(0x1CFA0A, {0xBA, 0x16, 0x00, 0x00, 0x00}));
        {
            uint32_t fmt[0x17];
            std::memcpy(fmt, img->base + 0x5FA850, sizeof(fmt));
            CHECK(fmt[6] == DXGI_FORMAT_R16G16B16A16_FLOAT && fmt[0x16] == DXGI_FORMAT_R11G11B10_FLOAT &&
                  fmt[0xF] == DXGI_FORMAT_R8G8B8A8_UNORM);
        }
        CHECK(bytes(0x1CFD46, {0xFF, 0x50, 0x08}) && bytes(0x1CFDD7, {0xFF, 0x50, 0x08}));
        // nothing the loader relocates inside the hashed bytes (the exe is ASLR-enabled)
        {
            std::vector<pinned::HashedRange> ranges(std::begin(pinned::kPostConsumers), std::end(pinned::kPostConsumers));
            ranges.push_back(pinned::kPostCallBlock);
            int entries = 0;
            const int inside = RelocsInside(*img, ranges, &entries);
            CHECK(entries > 1000 && inside == 0);
        }
        // none of the mod's other patch sites is inside the hashed bytes
        const std::vector<PatchSite> sites = ModPatchSites(*img);
        for (const PatchSite& st : sites) {
            for (const auto& r : pinned::kPostConsumers) CHECK(st.at + st.len <= r.begin || st.at >= r.end);
            CHECK(st.at + st.len <= pinned::kPostCallBlock.begin || st.at >= pinned::kPostCallBlock.end);
        }
        // install order: with the TAA call already redirected the check passes; once the pass timers wrap the post
        // call it does not (so the in-place hook is installed first)
        uint8_t saved[4];
        std::memcpy(saved, img->base + 0x1AFCF0, 4);
        const int32_t disp = 0x1000;
        std::memcpy(img->base + 0x1AFCF0, &disp, 4);
        CHECK(pinned::PostInputBytesOk(*img));
        std::memcpy(img->base + 0x1AFCF0, saved, 4);
        img->base[0x1AFD14] ^= 1;
        CHECK(!pinned::PostInputBytesOk(*img));
        img->base[0x1AFD14] ^= 1;
        // a different byte anywhere they rely on: off
        img->base[0x1AFD0D] ^= 1;  // mov r9,r14
        CHECK(!pinned::PostInputBytesOk(*img));
        img->base[0x1AFD0D] ^= 1;
        img->base[0x450B45] ^= 1;  // the bind recorder's copy of the SRV pointer
        CHECK(!pinned::PostConsumersOk(*img));
        img->base[0x450B45] ^= 1;
        img->base[0x1E0200] ^= 1;  // anywhere in the post chain
        CHECK(!pinned::PostConsumersOk(*img));
        img->base[0x1E0200] ^= 1;
        CHECK(pinned::PostInputBytesOk(*img) && pinned::PostConsumersOk(*img));
    }
    // ---- 0.11.0 environment-pass experiments and geometry statistics ----
    {
        const auto bytes = [&](uint32_t rva, std::initializer_list<uint8_t> b) {
            return std::memcmp(img->base + rva, b.begin(), b.size()) == 0;
        };
        CHECK(pinned::DirectDrawBytesOk(*img) && pinned::StateSortBytesOk(*img) && pinned::GeometryStatsBytesOk(*img) &&
              pinned::VendorCheckOk(*img));
        // the two wrapped calls: mov rcx,rsi; call - and they are the detail probes' own entries
        for (const auto* c : {&pinned::kEnvPassCall, &pinned::kPrepassCall}) {
            CHECK(pinned::CallMatches(*img, c->site, c->callee) && bytes(c->site - 3, {0x48, 0x8B, 0xCE}));
            int same = 0;
            for (const auto& pr : pinned::DetailProbes())
                same += pr.site == c->site && pr.callee == c->callee && std::strcmp(pr.label, c->label) == 0 &&
                        pr.pass == c->pass && pr.repeats == c->repeats;
            CHECK(same == 1);
        }
        CHECK(pinned::CallMatches(*img, 0x1AEF24, 0x1C07C0));  // occlusion cull 2 right before the env pass
        CHECK(bytes(0x1AEF31, {0x80, 0x7C, 0x24, 0x60, 0x00}));
        // the vendor check: its body, its only call, the dword's writer (device creation)
        CHECK(pinned::CallMatches(*img, pinned::kVendorCheckCall.site, pinned::kVendorCheckCall.callee));
        CHECK(std::memcmp(img->base + 0x456550, pinned::kVendorCheckBody, sizeof(pinned::kVendorCheckBody)) == 0);
        CHECK(bytes(0x455EA6, {0x89, 0x05}) && Rel32(img->base + 0x455EA6, 2, 6) == img->base + 0x77D098);
        CHECK(bytes(0x1C96C9, {0x84, 0xC0}));  // test al,al
        // the AMD prepass branch: ordinary items beyond 30.0 skipped (comiss [entry+8], xmm7 = 30.0; ja skip)
        {
            float k30;
            std::memcpy(&k30, img->base + 0x683A74, 4);
            CHECK(k30 == drawsort::kAmdPrepassDistance && Rel32(img->base + 0x1C971F, 4, 8) == img->base + 0x683A74);
            CHECK(bytes(0x1C9D69, {0x83, 0x79, 0x08, 0x01, 0x74}) && bytes(0x1C9D8F, {0x48, 0x83, 0x7A, 0x78, 0x00}) &&
                  bytes(0x1C9D96, {0x83, 0x7A, 0x70, 0x00, 0x77}) &&
                  bytes(0x1C9D9F, {0xF3, 0x0F, 0x10, 0x40, 0x08, 0x0F, 0x2F, 0xC7, 0x0F, 0x87}));
        }
        // literals the experiments rely on (also inside the hashed ranges)
        CHECK(bytes(0x1B0729, {0x83, 0x3D, 0x30, 0x5E, 0x8B, 0x00, 0x64}));
        CHECK(bytes(0x1C0D09, {0xC6, 0x05, 0xD1, 0x58, 0x8A, 0x00, 0x01}));
        CHECK(bytes(0x1BED4A, {0x40, 0x88, 0x35, 0x90, 0x78, 0x8A, 0x00}));
        CHECK(bytes(0x1C24DA, {0x44, 0x38, 0x05, 0x00, 0x41, 0x8A, 0x00, 0x74, 0x16, 0x8B, 0x05, 0xA7, 0x41, 0x8A, 0x00,
                               0x48, 0x6B, 0xD0, 0x38, 0x48, 0x8D, 0x05, 0xF4, 0x40, 0x8A, 0x00}));
        CHECK(bytes(0x1CBFDB, {0x48, 0x83, 0x7D, 0x60, 0x00}) && bytes(0x1CC019, {0x0F, 0x85, 0xB9, 0x06, 0x00, 0x00}));
        // the recorders each path calls: b5 multi-thread -> CDC20, b5 single-thread and b7 -> CBF10
        CHECK(pinned::CallMatches(*img, 0x1C2538, 0x1CDC20) && pinned::CallMatches(*img, 0x1C246C, 0x1CBF10) &&
              pinned::CallMatches(*img, 0x1C264C, 0x1CBF10));
        CHECK(pinned::CallMatches(*img, 0x1B0BAE, 0x1C2410) && pinned::CallMatches(*img, 0x1B0D75, 0x1C24A0));
        // the null-args branches record DrawIndexed (FUN_14044F0D0 -> node fn 0x44F940); the culled one indirect
        CHECK(pinned::CallMatches(*img, 0x1CC670, 0x44F0D0) && pinned::CallMatches(*img, 0x1CEA68, 0x44F210));
        // each hashed function range ends with its ret (B06B0's range ends at the b7 probe, its ret at 0x1B0C80)
        CHECK(img->base[0x1CEAC4] == 0xC3 && img->base[0x1CCE21] == 0xC3 && img->base[0x1B0C80] == 0xC3 &&
              pinned::kEnvPassFn.end == 0x1B0C4F);
        // the flatten: array and count copied from the b5 bucket (T + 0x658 / + 0x1C8 = cnt.b5)
        CHECK(bytes(0x1BFED9, {0x48, 0x8B, 0x82, 0x58, 0x06, 0x00, 0x00, 0x8B, 0x8A, 0xC8, 0x01, 0x00, 0x00, 0x48, 0x89,
                               0x82, 0x78, 0x06, 0x00, 0x00}));
        CHECK(0xA65EE0 + 0x678 == 0xA66558 && 0xA65EE0 + 0x1C8 == 0xA660A8 && pinned::FindData("cnt.b5")->rva == 0xA660A8);
        // every node fn the histogram names is a thunk that loads the D3D11 context (the sub-list node excepted)
        int thunks = 0;
        for (uint32_t r = 0x44F940; r < 0x44FE5A; ++r) {
            if (drawsort::KindOfFn(r) == drawsort::NodeKind::Other) continue;
            ++thunks;
            CHECK(img->base[r - 1] == 0xCC || img->base[r - 1] == 0xC3);
            if (drawsort::KindOfFn(r) == drawsort::NodeKind::SubList) {
                CHECK(bytes(r, {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x41, 0x10, 0x48, 0x8B, 0x00}));
                continue;
            }
            bool loadsCtx = false;
            for (uint32_t i = r; i < r + 0x60 && !loadsCtx; ++i) {
                const uint8_t* q = img->base + i;
                loadsCtx = (q[0] == 0x48 || q[0] == 0x4C) && q[1] == 0x8B && (q[2] & 0xC7) == 0x05 &&
                      Rel32(q, 3, 7) == img->base + 0x77D058;
            }
            CHECK(loadsCtx);
        }
        CHECK(thunks == 31);
        CHECK(bytes(0x44F9A0, {0x48, 0x8B, 0xD1, 0x48, 0x8B, 0x0D}) && bytes(0x44F9AA, {0x44, 0x8B, 0x42, 0x18}) &&
              bytes(0x44F9B1, {0x48, 0x8B, 0x52, 0x10, 0x48, 0xFF, 0xA0, 0x38, 0x01, 0x00, 0x00}));
        // no relocation, and none of the mod's patch sites, inside any new hashed range
        std::vector<pinned::HashedRange> ranges = {pinned::kEnvPassFn,      pinned::kEnvJobFn,       pinned::kEnvTreeFn,
                                                   pinned::kCharFn,         pinned::kArrayRecorderFn, pinned::kTreeRecorderFn,
                                                   pinned::kFlatten,        pinned::kNodeThunks};
        int entries = 0;
        CHECK(RelocsInside(*img, ranges, &entries) == 0 && entries > 1000);
        CHECK(RelocsInside(*img, {{0x456550, 0x45655E, 0, 0, 0}}, &entries) == 0);
        std::vector<PatchSite> sites = ModPatchSites(*img);
        for (const uint32_t at : {0x1AEF2Cu, 0x1AEEE0u, 0x1B0C4Fu, 0x1B0C5Bu}) sites.push_back({at, 5});
        for (const PatchSite& st : sites)
            for (const auto& r : ranges) CHECK(st.at + st.len <= r.begin || st.at >= r.end);
        // a different byte anywhere they rely on: n/a
        const auto flips = [&](uint32_t at, bool (*ok)(const ImageInfo&)) {
            img->base[at] ^= 1;
            const bool off = !ok(*img);
            img->base[at] ^= 1;
            return off && ok(*img);
        };
        CHECK(flips(0x1CC100, &pinned::DirectDrawBytesOk));   // inside CBF10 (b5 single-thread and b7)
        CHECK(flips(0x1C2620, &pinned::DirectDrawBytesOk));   // FUN_1401C25F0
        CHECK(flips(0x1BED4D, &pinned::DirectDrawBytesOk));   // the per-scene clear
        CHECK(flips(0x1B0800, &pinned::StateSortBytesOk));    // FUN_1401B06B0
        CHECK(flips(0x1BFEE2, &pinned::StateSortBytesOk));    // the flatten
        CHECK(flips(0x1CE000, &pinned::StateSortBytesOk));    // FUN_1401CDC20
        CHECK(flips(0x44FB45, &pinned::GeometryStatsBytesOk));
        CHECK(flips(0x45655B, &pinned::VendorCheckOk));       // sete
        CHECK(flips(0x1C96C5, &pinned::VendorCheckOk));       // the call's rel32
    }
    // ---- Phase 6b ----
    {
        // shadow distance restore: after the lighting CB fill (E8 0x1ADD88 -> FUN_1401B0F60, the only reader of the
        // distance copy before the fog) and its upload (E8 0x1ADDCE), before the fog (E8 0x1AEDD0)
        const auto& r = pinned::kShadowRestoreSite;
        CHECK(pinned::CallMatches(*img, r.site, r.callee));
        CHECK(pinned::CallMatches(*img, 0x1ADD88, 0x1B0F60) && pinned::CallMatches(*img, 0x1ADDCE, 0x44D830) &&
              pinned::CallMatches(*img, 0x1AEDD0, 0x1DB730));
        CHECK(r.site > 0x1ADDCE && r.site < 0x1AEDD0 && pinned::kExperimentsSite.site < 0x1ADD88);
        for (const auto& pr : pinned::DetailProbes()) CHECK(pr.site != r.site);
        float d200;  // the engine's distance (loaded at 0x1AC55B) and the fog's cap
        std::memcpy(&d200, img->base + 0x683A80, 4);
        CHECK(d200 == 200.f);
        // LOD: the 29 bytes around the distance computation, and both instance buffer calls with their lea
        CHECK(std::memcmp(img->base + pinned::kLodContextRva, pinned::kLodContext, sizeof(pinned::kLodContext)) == 0);
        static_assert(pinned::kLodCaveSite == pinned::kLodContextRva + 12);
        CHECK(pinned::CallMatches(*img, pinned::kInstMapSite.site, pinned::kInstMapSite.callee) &&
              pinned::CallMatches(*img, pinned::kInstUnmapSite.site, pinned::kInstUnmapSite.callee));
        for (const uint32_t at : {pinned::kInstMapLea, pinned::kInstUnmapLea}) {
            const uint8_t* p = img->base + at;
            CHECK(p[0] == 0x48 && p[1] == 0x8D && p[2] == 0x0D && Rel32(p, 3, 7) == img->base + 0xA66780);
        }
        static_assert(pinned::kInstMapLea + 7 == pinned::kInstMapSite.site &&
                      pinned::kInstUnmapLea + 7 == pinned::kInstUnmapSite.site);
    }
    for (const auto& d : pinned::AllData()) {
        const bool ok = pinned::DataMatches(*img, d);
        if (!ok) std::printf("FAIL data %s %#x (insn %#x)\n", d.name, d.rva, d.insn);
        CHECK(ok);
        CHECK(pinned::Address(*img, d.name) == img->base + d.rva);
    }
    if (const uint8_t* t = pinned::Address(*img, "shadow.split_table")) {
        // rows of 5 floats (0x14 bytes); the last entry of rows 2, 3 and 4 is 0.65, row 4 = {0, .025, .1, .25, .65}
        float row4[5];
        std::memcpy(row4, t + 4 * 0x14, sizeof(row4));
        CHECK(row4[0] == 0.f && Near(row4[1], 0.025, 1e-6) && Near(row4[2], 0.1, 1e-6) && Near(row4[3], 0.25, 1e-6) &&
              row4[4] == 0.65f);
        float last3;
        std::memcpy(&last3, t + 3 * 0x14 + 12, 4);
        CHECK(last3 == 0.65f);
    }
    // the experiments site runs after the environment apply (E8 FUN_1401B1410 at 0x1AD963) and before the shadow
    // distance read (0x1AD9D1); the scene-graph culling constant is 10
    CHECK(pinned::CallMatches(*img, 0x1AD963, 0x1B1410) && pinned::kExperimentsSite.site > 0x1AD963 &&
          pinned::kExperimentsSite.site < 0x1AD9D1);
    {
        float cull;
        std::memcpy(&cull, img->base + 0x726E70, 4);
        CHECK(cull == 10.f);
    }
    FreeLoadedImage(*img);
    return true;
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    bool ran = false, skipped = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wcscmp(argv[i], L"--unit") == 0) {
            ConfigTests();
            PerfWindowTests();
            DiagnoseTests();
            AbTests();
            NgxTests();
            CmdBufTests();
            InPlaceTests();
            ProbeStubTests();
            ExperimentAbTests();
            DrawSortTests();
            CpuProfTests();
            CpuSaveTests();
            GpuQueueTests();
            ReprojectTests();
            UpscalerParamsTests();
            HudRasterTests();
            ran = true;
        } else if (std::wcscmp(argv[i], L"--exe") == 0) {
            // an empty or missing path (OPWS_GAME_EXE not configured) skips the signature test
            skipped = !ExeTests(i + 1 < argc ? argv[++i] : L"") || skipped;
            ran = true;
        }
    }
    if (!ran) {
        std::printf("usage: opwsu_tests --unit | --exe <OPWS.exe>\n");
        return 2;
    }
    if (skipped && !g_failures) return kSkipped;
    std::printf(g_failures ? "%d FAILURE(S)\n" : "all tests passed\n", g_failures);
    return g_failures ? 1 : 0;
}
