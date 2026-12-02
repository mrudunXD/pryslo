#pragma once

#include "Config.h"
#include "SecurityHelper.h"

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>

namespace Pryslo {

struct SurfaceSettings {
    bool enabled = true;
    std::wstring sourceMode = L"file"; // "file" | "folder"
    std::wstring videoPath;
    std::wstring folderPath;
    std::wstring playlistOrder = L"sequential"; // "fixed" | "sequential" | "shuffle"
    std::wstring stretch = L"fill";             // "fill" | "fit" | "stretch"
    int fpsCap = 0;                             // 0 = native, 24, 30, 60
    double dimOpacity = 0.0;                    // 0.0 .. 0.85
    double playbackSpeed = 1.0;                 // 0.25 .. 4.0
    bool muted = true;
    double volume = 0.0;                        // 0.0 .. 1.0
    bool hardwareDecode = true;
    double trimStartSec = 0.0;                  // >= 0.0
    double trimEndSec = 0.0;                    // 0.0 = natural end
    double loopFadeSec = 0.0;                   // 0.0 = off, 0.4..1.2s smooth dip-to-black across loop
    int playlistIntervalSec = 0;                // 0 = rotate on video end
};

struct LockExtraSettings {
    std::wstring clockStyle = L"default";       // "default" | "minimal" | "editorial" | "dotmatrix" | "flip" | "hud"
    std::wstring clockPosition = L"top";        // "top" | "center" | "bottom"
    bool clock24h = false;
    bool clockShowSeconds = false;
    bool debloatLockScreen = true;
    bool lockNowPlaying = true;
    bool lockBatteryCapsule = true;
};

struct DesktopExtraSettings {
    bool syncWithLock = false;
    bool pauseOnFullscreen = true;
    bool pauseOnMaximized = true;
    std::wstring pauseApps;                     // comma-separated process names
    bool preferIntegratedGpu = true;            // pin D3D11/MF to iGPU on dual-GPU laptops
    int oledIdleMinutes = 0;                    // 0 = off, else fade to #000000 after N min idle
    bool oledPixelShift = false;                // subtle +/-3px drift
    bool autoMuteOnOtherAudio = false;          // mute wallpaper audio while Spotify/browser plays
    bool spanMonitors = false;                  // stretch one video across all monitors
    bool audioPrimaryOnly = true;               // play desktop audio only on primary monitor
    double parallaxStrength = 0.0;              // 0.0 .. 1.0
    bool visualizerEnabled = false;
    double visualizerOpacity = 0.75;            // 0.1 .. 1.0
    bool widgetEnabled = false;
    bool widgetShowClock = true;
    bool widgetShowStats = true;
    bool nowPlayingWidget = false;
    bool pomodoroEnabled = false;
    int pomodoroWorkMin = 25;
    int pomodoroBreakMin = 5;
    std::wstring ambientSound = L"none";        // "none" | "rain" | "brown" | "wind"
    double ambientVolume = 0.25;                // 0.0 .. 1.0
    std::wstring taskbarStyle = L"default";     // "default" | "clear" | "blur" | "acrylic" | "accent"
    bool taskbarDynamicOpaque = true;
    int cleanDeskIdleSec = 0;                   // 0 = off, 10, 30, 60
    bool chameleonAccent = false;
    bool autoProfileEnabled = false;
    std::map<std::wstring, std::wstring> monitorVideos;        // e.g. "\\\\.\\DISPLAY1" -> mp4 path
    std::map<std::wstring, std::wstring> virtualDesktopVideos; // e.g. "{GUID}" -> mp4 path
};

struct PowerSettings {
    bool pauseOnBatterySaver = true;
    bool pauseOnBattery = false;
    int batteryFpsCap = 30;
    bool pauseOnDisplayOff = true;
};

struct PrysloConfig {
    SurfaceSettings lock;
    LockExtraSettings lockExtra;
    SurfaceSettings desktop;
    DesktopExtraSettings desktopExtra;
    PowerSettings power;
};

namespace detail {

inline std::string WideToUtf8(const std::wstring& w)
{
    if (w.empty()) return {};
    int sz = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(sz), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), sz, nullptr, nullptr);
    return s;
}

inline std::wstring Utf8ToWide(const std::string& s)
{
    if (s.empty()) return {};
    int sz = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(sz), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), sz);
    return w;
}

inline std::string EscapeJson(const std::wstring& w)
{
    std::string in = WideToUtf8(w);
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\b') out += "\\b";
        else if (c == '\f') out += "\\f";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            char hex[8]{};
            snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned int>(c));
            out += hex;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

inline void SkipWs(const std::string& s, size_t& i)
{
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) {
        ++i;
    }
}

inline size_t SkipJsonString(const std::string& s, size_t openQuote)
{
    size_t i = openQuote + 1;
    while (i < s.size()) {
        if (s[i] == '\\') {
            i += 2;
            continue;
        }
        if (s[i] == '"') {
            return i + 1;
        }
        ++i;
    }
    return s.size();
}

inline bool ReadJsonStringToken(const std::string& s, size_t& pos, std::string& outUtf8)
{
    SkipWs(s, pos);
    if (pos >= s.size() || s[pos] != '"') return false;
    ++pos;
    outUtf8.clear();
    while (pos < s.size()) {
        char c = s[pos++];
        if (c == '"') {
            return true;
        }
        if (c == '\\' && pos < s.size()) {
            char esc = s[pos++];
            switch (esc) {
            case '"':  outUtf8.push_back('"'); break;
            case '\\': outUtf8.push_back('\\'); break;
            case '/':  outUtf8.push_back('/'); break;
            case 'b':  outUtf8.push_back('\b'); break;
            case 'f':  outUtf8.push_back('\f'); break;
            case 'n':  outUtf8.push_back('\n'); break;
            case 'r':  outUtf8.push_back('\r'); break;
            case 't':  outUtf8.push_back('\t'); break;
            case 'u':
                if (pos + 4 <= s.size()) {
                    auto parseHex4 = [&](size_t off) -> unsigned int {
                        unsigned int val = 0;
                        for (int k = 0; k < 4; ++k) {
                            char h = s[off + k];
                            val <<= 4;
                            if (h >= '0' && h <= '9') val |= (h - '0');
                            else if (h >= 'a' && h <= 'f') val |= (h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') val |= (h - 'A' + 10);
                        }
                        return val;
                    };
                    unsigned int cp = parseHex4(pos);
                    pos += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= s.size() &&
                        s[pos] == '\\' && s[pos + 1] == 'u')
                    {
                        unsigned int lo = parseHex4(pos + 2);
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            pos += 6;
                            std::wstring pair;
                            pair.push_back(static_cast<wchar_t>(cp));
                            pair.push_back(static_cast<wchar_t>(lo));
                            outUtf8 += WideToUtf8(pair);
                            break;
                        }
                    }
                    wchar_t wc = static_cast<wchar_t>(cp);
                    outUtf8 += WideToUtf8(std::wstring(1, wc));
                }
                break;
            default:
                outUtf8.push_back(esc);
                break;
            }
        } else {
            outUtf8.push_back(c);
        }
    }
    return false;
}

inline size_t SkipJsonValue(const std::string& s, size_t i)
{
    SkipWs(s, i);
    if (i >= s.size()) return s.size();
    if (s[i] == '"') return SkipJsonString(s, i);
    if (s[i] == '{' || s[i] == '[') {
        char open = s[i];
        char close = (open == '{') ? '}' : ']';
        int depth = 0;
        while (i < s.size()) {
            if (s[i] == '"') {
                i = SkipJsonString(s, i);
                continue;
            }
            if (s[i] == open) ++depth;
            else if (s[i] == close && --depth == 0) return i + 1;
            ++i;
        }
        return s.size();
    }
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' &&
           s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n')
    {
        ++i;
    }
    return i;
}

// Structural top-level lookup inside a JSON `{...}` object (ignores nested objects/arrays & string contents)
inline bool FindKeyValuePos(const std::string& obj, const std::string& key, size_t& outValPos)
{
    size_t i = 0;
    SkipWs(obj, i);
    if (i >= obj.size() || obj[i] != '{') return false;
    ++i;

    while (i < obj.size()) {
        SkipWs(obj, i);
        if (i >= obj.size() || obj[i] == '}') return false;
        if (obj[i] == ',') { ++i; continue; }
        if (obj[i] != '"') {
            i = SkipJsonValue(obj, i);
            continue;
        }

        std::string foundKey;
        if (!ReadJsonStringToken(obj, i, foundKey)) return false;
        SkipWs(obj, i);
        if (i >= obj.size() || obj[i] != ':') return false;
        ++i;
        SkipWs(obj, i);

        if (foundKey == key) {
            outValPos = i;
            return i < obj.size();
        }
        i = SkipJsonValue(obj, i);
    }
    return false;
}

inline std::string ExtractSection(const std::string& json, const std::string& section)
{
    size_t valPos = 0;
    if (!FindKeyValuePos(json, section, valPos) || valPos >= json.size() || json[valPos] != '{') {
        return {};
    }
    size_t endPos = SkipJsonValue(json, valPos);
    return json.substr(valPos, endPos - valPos);
}

inline std::wstring GetJsonString(const std::string& obj, const std::string& key, const std::wstring& defVal)
{
    size_t v = 0;
    if (!FindKeyValuePos(obj, key, v) || obj[v] != '"') return defVal;
    std::string utf8;
    if (!ReadJsonStringToken(obj, v, utf8)) return defVal;
    return Utf8ToWide(utf8);
}

inline bool GetJsonBool(const std::string& obj, const std::string& key, bool defVal)
{
    size_t v = 0;
    if (!FindKeyValuePos(obj, key, v)) return defVal;
    if (obj.compare(v, 4, "true") == 0) return true;
    if (obj.compare(v, 5, "false") == 0) return false;
    return defVal;
}

inline double GetJsonDouble(const std::string& obj, const std::string& key, double defVal)
{
    size_t v = 0;
    if (!FindKeyValuePos(obj, key, v)) return defVal;
    char* endPtr = nullptr;
    double d = std::strtod(obj.c_str() + v, &endPtr);
    return (endPtr != obj.c_str() + v) ? d : defVal;
}

inline int GetJsonInt(const std::string& obj, const std::string& key, int defVal)
{
    return static_cast<int>(GetJsonDouble(obj, key, static_cast<double>(defVal)));
}

inline void ParseStringMapSection(const std::string& parentSec, const char* key, std::map<std::wstring, std::wstring>& outMap)
{
    outMap.clear();
    std::string monObj = ExtractSection(parentSec, key);
    if (monObj.empty()) return;

    size_t i = 0;
    SkipWs(monObj, i);
    if (i >= monObj.size() || monObj[i] != '{') return;
    ++i;

    while (i < monObj.size()) {
        SkipWs(monObj, i);
        if (i >= monObj.size() || monObj[i] == '}') break;
        if (monObj[i] == ',') { ++i; continue; }

        std::string kUtf8;
        if (!ReadJsonStringToken(monObj, i, kUtf8)) break;
        SkipWs(monObj, i);
        if (i >= monObj.size() || monObj[i] != ':') break;
        ++i;

        std::string vUtf8;
        if (!ReadJsonStringToken(monObj, i, vUtf8)) {
            i = SkipJsonValue(monObj, i);
            continue;
        }
        std::wstring wk = Utf8ToWide(kUtf8);
        std::wstring wv = Utf8ToWide(vUtf8);
        if (!wk.empty() && !wv.empty()) {
            outMap[wk] = wv;
        }
    }
}

inline void ParseSurface(const std::string& sec, SurfaceSettings& s)
{
    if (sec.empty()) return;
    s.enabled        = GetJsonBool(sec, "enabled", s.enabled);
    s.sourceMode     = GetJsonString(sec, "sourceMode", s.sourceMode);
    s.videoPath      = GetJsonString(sec, "videoPath", s.videoPath);
    s.folderPath     = GetJsonString(sec, "folderPath", s.folderPath);
    s.playlistOrder  = GetJsonString(sec, "playlistOrder", s.playlistOrder);
    s.stretch        = GetJsonString(sec, "stretch", s.stretch);
    s.fpsCap         = GetJsonInt(sec, "fpsCap", s.fpsCap);
    s.dimOpacity     = GetJsonDouble(sec, "dimOpacity", s.dimOpacity);
    s.playbackSpeed  = GetJsonDouble(sec, "playbackSpeed", s.playbackSpeed);
    s.muted               = GetJsonBool(sec, "muted", s.muted);
    s.volume              = GetJsonDouble(sec, "volume", s.volume);
    s.hardwareDecode      = GetJsonBool(sec, "hardwareDecode", s.hardwareDecode);
    s.trimStartSec        = GetJsonDouble(sec, "trimStartSec", s.trimStartSec);
    s.trimEndSec          = GetJsonDouble(sec, "trimEndSec", s.trimEndSec);
    s.loopFadeSec         = GetJsonDouble(sec, "loopFadeSec", s.loopFadeSec);
    s.playlistIntervalSec = GetJsonInt(sec, "playlistIntervalSec", s.playlistIntervalSec);
}

inline void WriteSurfaceJson(std::ostringstream& os, const SurfaceSettings& s, const DesktopExtraSettings* extra)
{
    os << "    \"enabled\": " << (s.enabled ? "true" : "false") << ",\n"
       << "    \"sourceMode\": \"" << EscapeJson(s.sourceMode) << "\",\n"
       << "    \"videoPath\": \"" << EscapeJson(s.videoPath) << "\",\n"
       << "    \"folderPath\": \"" << EscapeJson(s.folderPath) << "\",\n"
       << "    \"playlistOrder\": \"" << EscapeJson(s.playlistOrder) << "\",\n"
       << "    \"stretch\": \"" << EscapeJson(s.stretch) << "\",\n"
       << "    \"fpsCap\": " << s.fpsCap << ",\n"
       << "    \"dimOpacity\": " << s.dimOpacity << ",\n"
       << "    \"playbackSpeed\": " << s.playbackSpeed << ",\n"
       << "    \"muted\": " << (s.muted ? "true" : "false") << ",\n"
       << "    \"volume\": " << s.volume << ",\n"
       << "    \"hardwareDecode\": " << (s.hardwareDecode ? "true" : "false") << ",\n"
       << "    \"trimStartSec\": " << s.trimStartSec << ",\n"
       << "    \"trimEndSec\": " << s.trimEndSec << ",\n"
       << "    \"loopFadeSec\": " << s.loopFadeSec << ",\n"
       << "    \"playlistIntervalSec\": " << s.playlistIntervalSec;

    if (extra) {
        auto writeMap = [&](const char* mapKey, const std::map<std::wstring, std::wstring>& m, bool trailingComma) {
            os << "    \"" << mapKey << "\": {";
            bool first = true;
            for (auto const& [k, v] : m) {
                if (!first) os << ",";
                os << "\n      \"" << EscapeJson(k) << "\": \"" << EscapeJson(v) << "\"";
                first = false;
            }
            os << (first ? "}" : "\n    }") << (trailingComma ? ",\n" : "\n");
        };
        os << ",\n"
           << "    \"syncWithLock\": " << (extra->syncWithLock ? "true" : "false") << ",\n"
           << "    \"pauseOnFullscreen\": " << (extra->pauseOnFullscreen ? "true" : "false") << ",\n"
           << "    \"pauseOnMaximized\": " << (extra->pauseOnMaximized ? "true" : "false") << ",\n"
           << "    \"pauseApps\": \"" << EscapeJson(extra->pauseApps) << "\",\n"
           << "    \"preferIntegratedGpu\": " << (extra->preferIntegratedGpu ? "true" : "false") << ",\n"
           << "    \"oledIdleMinutes\": " << extra->oledIdleMinutes << ",\n"
           << "    \"oledPixelShift\": " << (extra->oledPixelShift ? "true" : "false") << ",\n"
           << "    \"autoMuteOnOtherAudio\": " << (extra->autoMuteOnOtherAudio ? "true" : "false") << ",\n"
           << "    \"spanMonitors\": " << (extra->spanMonitors ? "true" : "false") << ",\n"
           << "    \"audioPrimaryOnly\": " << (extra->audioPrimaryOnly ? "true" : "false") << ",\n"
           << "    \"parallaxStrength\": " << extra->parallaxStrength << ",\n"
           << "    \"visualizerEnabled\": " << (extra->visualizerEnabled ? "true" : "false") << ",\n"
           << "    \"visualizerOpacity\": " << extra->visualizerOpacity << ",\n"
           << "    \"widgetEnabled\": " << (extra->widgetEnabled ? "true" : "false") << ",\n"
           << "    \"widgetShowClock\": " << (extra->widgetShowClock ? "true" : "false") << ",\n"
           << "    \"widgetShowStats\": " << (extra->widgetShowStats ? "true" : "false") << ",\n"
           << "    \"nowPlayingWidget\": " << (extra->nowPlayingWidget ? "true" : "false") << ",\n"
           << "    \"pomodoroEnabled\": " << (extra->pomodoroEnabled ? "true" : "false") << ",\n"
           << "    \"pomodoroWorkMin\": " << extra->pomodoroWorkMin << ",\n"
           << "    \"pomodoroBreakMin\": " << extra->pomodoroBreakMin << ",\n"
           << "    \"ambientSound\": \"" << EscapeJson(extra->ambientSound) << "\",\n"
           << "    \"ambientVolume\": " << extra->ambientVolume << ",\n"
           << "    \"taskbarStyle\": \"" << EscapeJson(extra->taskbarStyle) << "\",\n"
           << "    \"taskbarDynamicOpaque\": " << (extra->taskbarDynamicOpaque ? "true" : "false") << ",\n"
           << "    \"cleanDeskIdleSec\": " << extra->cleanDeskIdleSec << ",\n"
           << "    \"chameleonAccent\": " << (extra->chameleonAccent ? "true" : "false") << ",\n"
           << "    \"autoProfileEnabled\": " << (extra->autoProfileEnabled ? "true" : "false") << ",\n";
        writeMap("monitors", extra->monitorVideos, true);
        writeMap("virtualDesktops", extra->virtualDesktopVideos, false);
    } else {
        os << "\n";
    }
}

} // namespace detail

inline PrysloConfig LoadConfig(const wchar_t* path = kConfigPath)
{
    PrysloConfig cfg;
    HANDLE hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return cfg;
    }

    LARGE_INTEGER sz{};
    GetFileSizeEx(hFile, &sz);
    std::string json;
    if (sz.QuadPart > 0 && sz.QuadPart < 1024 * 1024) {
        json.resize(static_cast<size_t>(sz.QuadPart));
        DWORD readBytes = 0;
        ReadFile(hFile, json.data(), static_cast<DWORD>(json.size()), &readBytes, nullptr);
        json.resize(readBytes);
    }
    CloseHandle(hFile);

    std::string lockSec = detail::ExtractSection(json, "lock");
    detail::ParseSurface(lockSec, cfg.lock);
    if (!lockSec.empty()) {
        cfg.lockExtra.clockStyle         = detail::GetJsonString(lockSec, "clockStyle", cfg.lockExtra.clockStyle);
        cfg.lockExtra.clockPosition      = detail::GetJsonString(lockSec, "clockPosition", cfg.lockExtra.clockPosition);
        cfg.lockExtra.clock24h           = detail::GetJsonBool(lockSec, "clock24h", cfg.lockExtra.clock24h);
        cfg.lockExtra.clockShowSeconds   = detail::GetJsonBool(lockSec, "clockShowSeconds", cfg.lockExtra.clockShowSeconds);
        cfg.lockExtra.debloatLockScreen  = detail::GetJsonBool(lockSec, "debloatLockScreen", cfg.lockExtra.debloatLockScreen);
        cfg.lockExtra.lockNowPlaying     = detail::GetJsonBool(lockSec, "lockNowPlaying", cfg.lockExtra.lockNowPlaying);
        cfg.lockExtra.lockBatteryCapsule = detail::GetJsonBool(lockSec, "lockBatteryCapsule", cfg.lockExtra.lockBatteryCapsule);
    }

    std::string deskSec = detail::ExtractSection(json, "desktop");
    detail::ParseSurface(deskSec, cfg.desktop);
    if (!deskSec.empty()) {
        cfg.desktopExtra.syncWithLock         = detail::GetJsonBool(deskSec, "syncWithLock", cfg.desktopExtra.syncWithLock);
        cfg.desktopExtra.pauseOnFullscreen    = detail::GetJsonBool(deskSec, "pauseOnFullscreen", cfg.desktopExtra.pauseOnFullscreen);
        cfg.desktopExtra.pauseOnMaximized     = detail::GetJsonBool(deskSec, "pauseOnMaximized", cfg.desktopExtra.pauseOnMaximized);
        cfg.desktopExtra.pauseApps            = detail::GetJsonString(deskSec, "pauseApps", cfg.desktopExtra.pauseApps);
        cfg.desktopExtra.preferIntegratedGpu  = detail::GetJsonBool(deskSec, "preferIntegratedGpu", cfg.desktopExtra.preferIntegratedGpu);
        cfg.desktopExtra.oledIdleMinutes      = detail::GetJsonInt(deskSec, "oledIdleMinutes", cfg.desktopExtra.oledIdleMinutes);
        cfg.desktopExtra.oledPixelShift       = detail::GetJsonBool(deskSec, "oledPixelShift", cfg.desktopExtra.oledPixelShift);
        cfg.desktopExtra.autoMuteOnOtherAudio = detail::GetJsonBool(deskSec, "autoMuteOnOtherAudio", cfg.desktopExtra.autoMuteOnOtherAudio);
        cfg.desktopExtra.spanMonitors         = detail::GetJsonBool(deskSec, "spanMonitors", cfg.desktopExtra.spanMonitors);
        cfg.desktopExtra.audioPrimaryOnly     = detail::GetJsonBool(deskSec, "audioPrimaryOnly", cfg.desktopExtra.audioPrimaryOnly);
        cfg.desktopExtra.parallaxStrength     = detail::GetJsonDouble(deskSec, "parallaxStrength", cfg.desktopExtra.parallaxStrength);
        cfg.desktopExtra.visualizerEnabled    = detail::GetJsonBool(deskSec, "visualizerEnabled", cfg.desktopExtra.visualizerEnabled);
        cfg.desktopExtra.visualizerOpacity    = detail::GetJsonDouble(deskSec, "visualizerOpacity", cfg.desktopExtra.visualizerOpacity);
        cfg.desktopExtra.widgetEnabled        = detail::GetJsonBool(deskSec, "widgetEnabled", cfg.desktopExtra.widgetEnabled);
        cfg.desktopExtra.widgetShowClock      = detail::GetJsonBool(deskSec, "widgetShowClock", cfg.desktopExtra.widgetShowClock);
        cfg.desktopExtra.widgetShowStats      = detail::GetJsonBool(deskSec, "widgetShowStats", cfg.desktopExtra.widgetShowStats);
        cfg.desktopExtra.nowPlayingWidget     = detail::GetJsonBool(deskSec, "nowPlayingWidget", cfg.desktopExtra.nowPlayingWidget);
        cfg.desktopExtra.pomodoroEnabled      = detail::GetJsonBool(deskSec, "pomodoroEnabled", cfg.desktopExtra.pomodoroEnabled);
        cfg.desktopExtra.pomodoroWorkMin      = detail::GetJsonInt(deskSec, "pomodoroWorkMin", cfg.desktopExtra.pomodoroWorkMin);
        cfg.desktopExtra.pomodoroBreakMin     = detail::GetJsonInt(deskSec, "pomodoroBreakMin", cfg.desktopExtra.pomodoroBreakMin);
        cfg.desktopExtra.ambientSound         = detail::GetJsonString(deskSec, "ambientSound", cfg.desktopExtra.ambientSound);
        cfg.desktopExtra.ambientVolume        = detail::GetJsonDouble(deskSec, "ambientVolume", cfg.desktopExtra.ambientVolume);
        cfg.desktopExtra.taskbarStyle         = detail::GetJsonString(deskSec, "taskbarStyle", cfg.desktopExtra.taskbarStyle);
        cfg.desktopExtra.taskbarDynamicOpaque = detail::GetJsonBool(deskSec, "taskbarDynamicOpaque", cfg.desktopExtra.taskbarDynamicOpaque);
        cfg.desktopExtra.cleanDeskIdleSec     = detail::GetJsonInt(deskSec, "cleanDeskIdleSec", cfg.desktopExtra.cleanDeskIdleSec);
        cfg.desktopExtra.chameleonAccent      = detail::GetJsonBool(deskSec, "chameleonAccent", cfg.desktopExtra.chameleonAccent);
        cfg.desktopExtra.autoProfileEnabled   = detail::GetJsonBool(deskSec, "autoProfileEnabled", cfg.desktopExtra.autoProfileEnabled);
        detail::ParseStringMapSection(deskSec, "monitors", cfg.desktopExtra.monitorVideos);
        detail::ParseStringMapSection(deskSec, "virtualDesktops", cfg.desktopExtra.virtualDesktopVideos);
    }

    std::string powSec = detail::ExtractSection(json, "power");
    if (!powSec.empty()) {
        cfg.power.pauseOnBatterySaver = detail::GetJsonBool(powSec, "pauseOnBatterySaver", cfg.power.pauseOnBatterySaver);
        cfg.power.pauseOnBattery      = detail::GetJsonBool(powSec, "pauseOnBattery", cfg.power.pauseOnBattery);
        cfg.power.batteryFpsCap       = detail::GetJsonInt(powSec, "batteryFpsCap", cfg.power.batteryFpsCap);
        cfg.power.pauseOnDisplayOff   = detail::GetJsonBool(powSec, "pauseOnDisplayOff", cfg.power.pauseOnDisplayOff);
    }
    return cfg;
}

inline bool SaveConfig(const PrysloConfig& cfg, const wchar_t* path = kConfigPath)
{
    EnsurePrysloDirectories();

    std::ostringstream os;
    os << "{\n"
       << "  \"lock\": {\n";
    detail::WriteSurfaceJson(os, cfg.lock, nullptr);
    os << "  ,\n"
       << "    \"clockStyle\": \"" << detail::EscapeJson(cfg.lockExtra.clockStyle) << "\",\n"
       << "    \"clockPosition\": \"" << detail::EscapeJson(cfg.lockExtra.clockPosition) << "\",\n"
       << "    \"clock24h\": " << (cfg.lockExtra.clock24h ? "true" : "false") << ",\n"
       << "    \"clockShowSeconds\": " << (cfg.lockExtra.clockShowSeconds ? "true" : "false") << ",\n"
       << "    \"debloatLockScreen\": " << (cfg.lockExtra.debloatLockScreen ? "true" : "false") << ",\n"
       << "    \"lockNowPlaying\": " << (cfg.lockExtra.lockNowPlaying ? "true" : "false") << ",\n"
       << "    \"lockBatteryCapsule\": " << (cfg.lockExtra.lockBatteryCapsule ? "true" : "false") << "\n"
       << "  },\n"
       << "  \"desktop\": {\n";
    detail::WriteSurfaceJson(os, cfg.desktop, &cfg.desktopExtra);
    os << "  },\n"
       << "  \"power\": {\n"
       << "    \"pauseOnBatterySaver\": " << (cfg.power.pauseOnBatterySaver ? "true" : "false") << ",\n"
       << "    \"pauseOnBattery\": " << (cfg.power.pauseOnBattery ? "true" : "false") << ",\n"
       << "    \"batteryFpsCap\": " << cfg.power.batteryFpsCap << ",\n"
       << "    \"pauseOnDisplayOff\": " << (cfg.power.pauseOnDisplayOff ? "true" : "false") << "\n"
       << "  }\n"
       << "}\n";

    std::string data = os.str();
    std::wstring tmpPath = std::wstring(path) + L".tmp." + std::to_wstring(GetCurrentProcessId());
    if (IsReparsePointAttributes(GetFileAttributesW(tmpPath.c_str()))) {
        DeleteFileW(tmpPath.c_str());
    }
    HANDLE hFile = OpenSafeNoReparse(tmpPath.c_str(), GENERIC_WRITE | READ_CONTROL | WRITE_DAC, 0,
        CREATE_ALWAYS);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(hFile, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    if (ok) FlushFileBuffers(hFile);
    CloseHandle(hFile);

    if (!ok || written != data.size()) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    GrantAppContainerAccess(tmpPath.c_str(), false, GENERIC_READ);
    GrantUsersAccess(tmpPath.c_str(), false, GENERIC_READ | GENERIC_WRITE | DELETE);
    if (IsReparsePointAttributes(GetFileAttributesW(path))) {
        DeleteFileW(path);
    }
    bool moved = false;
    for (int i = 0; i < 6; ++i) {
        if (MoveFileExW(tmpPath.c_str(), path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            moved = true;
            break;
        }
        Sleep(20);
    }
    if (!moved) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    GrantAppContainerAccess(path, false, GENERIC_READ);
    GrantUsersAccess(path, false, GENERIC_READ | GENERIC_WRITE | DELETE);
    return true;
}

} // namespace Pryslo
