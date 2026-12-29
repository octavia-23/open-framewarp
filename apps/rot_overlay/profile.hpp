#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace rot_overlay {

struct GameProfile {
    std::optional<double> fov;
    std::optional<double> sens;
    std::optional<double> delayMs;
    std::optional<bool> delayLocked;
    std::optional<double> vrrHz;
    std::optional<double> overscan;
    std::optional<bool> staticHud;
    std::optional<std::string> preset;
    std::optional<bool> cubic;
    std::optional<double> edgeBudget;
    std::optional<bool> invertY;
    std::optional<double> maxWarpDeg;
};

namespace profile_detail {

inline std::string trim(const std::string& s)
{
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

inline std::string toLowerAscii(std::string s)
{
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    }
    return s;
}

inline bool parseDoubleStrict(const std::string& s, double& out)
{
    const std::string t = trim(s);
    if (t.empty()) return false;
    double val = 0.0;
    const auto res = std::from_chars(t.data(), t.data() + t.size(), val);
    if (res.ec != std::errc{} || res.ptr != t.data() + t.size() || !std::isfinite(val)) {
        return false;
    }
    out = val;
    return true;
}

inline bool parseBoolStrict(const std::string& s, bool& out)
{
    const std::string t = toLowerAscii(trim(s));
    if (t == "1" || t == "true" || t == "yes" || t == "on") { out = true; return true; }
    if (t == "0" || t == "false" || t == "no" || t == "off") { out = false; return true; }
    return false;
}

inline std::string formatDouble(double v, int maxDecimals = 6)
{
    char buf[64]{};
    const auto res = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed, maxDecimals);
    if (res.ec != std::errc{}) return "0";
    std::string out(buf, res.ptr);
    if (out.find('.') != std::string::npos) {
        while (!out.empty() && out.back() == '0') out.pop_back();
        if (!out.empty() && out.back() == '.') out.pop_back();
    }
    if (out == "-0") out = "0";
    return out;
}

inline std::wstring utf8ToWidePath(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

inline std::string wideToUtf8Str(const std::wstring& s)
{
    if (s.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

inline bool readAllBytes(const std::wstring& path, std::string& out)
{
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || size.QuadPart > (16ll * 1024 * 1024)) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(size.QuadPart));
    size_t offset = 0;
    while (offset < out.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - offset, 1u << 20));
        DWORD read = 0;
        if (!ReadFile(h, out.data() + offset, chunk, &read, nullptr)) {
            CloseHandle(h);
            out.clear();
            return false;
        }
        if (read == 0) break;
        offset += read;
    }
    out.resize(offset);
    CloseHandle(h);
    return true;
}

inline bool writeAllBytesAtomic(const std::wstring& path, const std::string& data)
{
    static uint32_t s_counter = 0;
    const uint32_t id = ++s_counter;
    const std::wstring tmpPath = path + L".tmp." + std::to_wstring(GetCurrentProcessId()) +
                                 L"." + std::to_wstring(id);

    HANDLE h = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    bool ok = true;
    size_t offset = 0;
    while (offset < data.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - offset, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(h, data.data() + offset, chunk, &written, nullptr) || written != chunk) {
            ok = false;
            break;
        }
        offset += chunk;
    }
    if (ok && !FlushFileBuffers(h)) {
        ok = false;
    }
    CloseHandle(h);

    if (!ok) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    if (!MoveFileExW(tmpPath.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

inline void applyKey(GameProfile& p, const std::string& rawKey, const std::string& rawVal)
{
    const std::string key = toLowerAscii(trim(rawKey));
    double dv = 0.0;
    bool bv = false;
    if (key == "fov") {
        if (parseDoubleStrict(rawVal, dv)) p.fov = std::clamp(dv, 20.0, 140.0);
    } else if (key == "sens") {
        if (parseDoubleStrict(rawVal, dv) && dv > 0.0) p.sens = std::clamp(dv, 0.0001, 10.0);
    } else if (key == "delayms" || key == "delay_ms") {
        if (parseDoubleStrict(rawVal, dv)) p.delayMs = std::clamp(dv, 0.0, 250.0);
    } else if (key == "delaylocked" || key == "delay_locked") {
        if (parseBoolStrict(rawVal, bv)) p.delayLocked = bv;
    } else if (key == "vrrhz" || key == "vrr_hz") {
        if (parseDoubleStrict(rawVal, dv) && dv >= 1.0 && dv <= 10000.0) p.vrrHz = dv;
    } else if (key == "overscan") {
        if (parseDoubleStrict(rawVal, dv)) p.overscan = std::clamp(dv, 1.0, 1.25);
    } else if (key == "preset") {
        const auto name = toLowerAscii(trim(rawVal));
        if (name == "performance" || name == "balanced" || name == "quality") p.preset = name;
    } else if (key == "cubic") {
        if (parseBoolStrict(rawVal, bv)) p.cubic = bv;
    } else if (key == "edgebudget") {
        if (parseDoubleStrict(rawVal, dv)) p.edgeBudget = std::clamp(dv,0.0,12.0);
    } else if (key == "statichud" || key == "static_hud") {
        if (parseBoolStrict(rawVal, bv)) p.staticHud = bv;
    } else if (key == "inverty" || key == "invert_y") {
        if (parseBoolStrict(rawVal, bv)) p.invertY = bv;
    } else if (key == "maxwarpdeg" || key == "max_warp_deg") {
        if (parseDoubleStrict(rawVal, dv)) p.maxWarpDeg = std::clamp(dv, 0.5, 45.0);
    }
}

inline std::vector<std::pair<std::string, std::string>> serializeProfile(const GameProfile& p)
{
    std::vector<std::pair<std::string, std::string>> out;
    if (p.fov)         out.emplace_back("fov", formatDouble(*p.fov, 3));
    if (p.sens)        out.emplace_back("sens", formatDouble(*p.sens, 6));
    if (p.delayMs)     out.emplace_back("delayMs", formatDouble(*p.delayMs, 3));
    if (p.delayLocked) out.emplace_back("delayLocked", *p.delayLocked ? "1" : "0");
    if (p.vrrHz)       out.emplace_back("vrrHz", formatDouble(*p.vrrHz, 3));
    if (p.overscan)    out.emplace_back("overscan", formatDouble(*p.overscan, 4));
    if (p.preset) out.emplace_back("preset",*p.preset);
    if (p.cubic) out.emplace_back("cubic",*p.cubic ? "1" : "0");
    if (p.edgeBudget) out.emplace_back("edgeBudget",formatDouble(*p.edgeBudget,3));
    if (p.staticHud)   out.emplace_back("staticHud", *p.staticHud ? "1" : "0");
    if (p.invertY)     out.emplace_back("invertY", *p.invertY ? "1" : "0");
    if (p.maxWarpDeg)  out.emplace_back("maxWarpDeg", formatDouble(*p.maxWarpDeg, 3));
    return out;
}

inline std::string canonicalizeProfileKey(const std::string& rawKey)
{
    const std::string k = toLowerAscii(trim(rawKey));
    if (k == "delay_ms") return "delayms";
    if (k == "delay_locked") return "delaylocked";
    if (k == "vrr_hz") return "vrrhz";
    if (k == "static_hud") return "statichud";
    if (k == "invert_y") return "inverty";
    if (k == "max_warp_deg") return "maxwarpdeg";
    return k;
}

inline std::vector<std::string> splitLines(const std::string& text)
{
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < text.size()) {
        const size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            std::string line = text.substr(start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(std::move(line));
            break;
        }
        std::string line = text.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        start = nl + 1;
    }
    return lines;
}

} // namespace profile_detail

// Sanitizes an exe basename or window title into a safe lowercase INI section name.
inline std::string sanitizeSectionName(const std::wstring& raw)
{
    const std::string utf8 = profile_detail::wideToUtf8Str(raw);
    std::string out;
    out.reserve(std::min<size_t>(utf8.size(), 80));
    bool lastUnderscore = false;
    for (unsigned char ch : utf8) {
        char mapped = 0;
        if (ch >= 'A' && ch <= 'Z') mapped = static_cast<char>(ch + 32);
        else if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '-') {
            mapped = static_cast<char>(ch);
        } else {
            mapped = '_';
        }
        if (mapped == '_') {
            if (!out.empty() && !lastUnderscore) {
                out.push_back('_');
                lastUnderscore = true;
            }
        } else {
            out.push_back(mapped);
            lastUnderscore = false;
        }
        if (out.size() >= 80) break;
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    while (!out.empty() && out.front() == '_') out.erase(out.begin());
    return out.empty() ? std::string("default") : out;
}

// Extracts executable basename (e.g. L"ULTRAKILL.exe") for the process owning `hwnd`.
inline std::wstring resolveWindowExeBasename(HWND hwnd)
{
    if (!hwnd) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return {};
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return {};
    wchar_t buf[MAX_PATH * 2]{};
    DWORD cap = static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]));
    std::wstring base;
    if (QueryFullProcessImageNameW(proc, 0, buf, &cap) && cap > 0) {
        std::wstring full(buf, cap);
        const size_t slash = full.find_last_of(L"\\/");
        base = (slash == std::wstring::npos) ? full : full.substr(slash + 1);
    }
    CloseHandle(proc);
    return base;
}

// Returns `<exe_dir>\open-framewarp-overlay.ini`.
inline std::wstring defaultConfigPath()
{
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) {
        return L"open-framewarp-overlay.ini";
    }
    std::wstring exePath(buf, n);
    const size_t slash = exePath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return L"open-framewarp-overlay.ini";
    return exePath.substr(0, slash + 1) + L"open-framewarp-overlay.ini";
}

// Selects sanitized exe basename when available, else sanitized window title.
inline std::string resolveProfileSection(HWND hwnd, const std::wstring& title)
{
    const std::wstring exe = resolveWindowExeBasename(hwnd);
    if (!exe.empty()) return sanitizeSectionName(exe);
    return sanitizeSectionName(title);
}

// Reads a single game section from an INI file. Returns true if the section existed.
inline bool loadGameProfile(const std::wstring& path, const std::string& rawSection,
                            GameProfile& out, bool* outSectionFound = nullptr)
{
    out = {};
    if (outSectionFound) *outSectionFound = false;
    if (path.empty()) return false;

    std::string content;
    if (!profile_detail::readAllBytes(path, content)) return false;

    const std::string target = profile_detail::toLowerAscii(
        sanitizeSectionName(profile_detail::utf8ToWidePath(rawSection)));
    // Strip UTF-8 BOM if present.
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF) {
        content.erase(0, 3);
    }

    const auto lines = profile_detail::splitLines(content);
    bool inTarget = false;
    bool found = false;
    for (const auto& line : lines) {
        const std::string t = profile_detail::trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '#') continue;
        if (t.front() == '[' && t.back() == ']' && t.size() >= 2) {
            const std::string sec = profile_detail::toLowerAscii(
                profile_detail::trim(t.substr(1, t.size() - 2)));
            inTarget = (sec == target);
            if (inTarget) found = true;
            continue;
        }
        if (!inTarget) continue;
        const size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        profile_detail::applyKey(out, t.substr(0, eq), t.substr(eq + 1));
    }
    if (outSectionFound) *outSectionFound = found;
    return found;
}

// Atomically creates or updates `section` inside `path`, preserving comments and all other sections.
inline bool saveGameProfile(const std::wstring& path, const std::string& rawSection,
                            const GameProfile& profile)
{
    if (path.empty()) return false;
    const std::string safeSection = profile_detail::toLowerAscii(
        sanitizeSectionName(profile_detail::utf8ToWidePath(rawSection)));
    const auto kvList = profile_detail::serializeProfile(profile);

    std::string existing;
    const bool hadFile = profile_detail::readAllBytes(path, existing);
    if (hadFile && existing.size() >= 3 &&
        static_cast<unsigned char>(existing[0]) == 0xEF &&
        static_cast<unsigned char>(existing[1]) == 0xBB &&
        static_cast<unsigned char>(existing[2]) == 0xBF) {
        existing.erase(0, 3);
    }

    std::map<std::string, std::string> pending;
    std::map<std::string, std::string> canonicalKeyName;
    for (const auto& [k, v] : kvList) {
        const std::string ck = profile_detail::canonicalizeProfileKey(k);
        pending[ck] = v;
        canonicalKeyName[ck] = k;
    }

    std::vector<std::string> outLines;
    bool sectionFound = false;
    bool inTarget = false;
    size_t targetInsertIdx = 0;

    auto flushPendingAt = [&](size_t idx) {
        for (const auto& [k, v] : kvList) {
            const std::string ck = profile_detail::canonicalizeProfileKey(k);
            auto it = pending.find(ck);
            if (it != pending.end()) {
                outLines.insert(outLines.begin() + static_cast<ptrdiff_t>(idx), k + "=" + it->second);
                ++idx;
                pending.erase(it);
            }
        }
    };

    if (hadFile) {
        const auto lines = profile_detail::splitLines(existing);
        for (const auto& line : lines) {
            const std::string t = profile_detail::trim(line);
            if (!t.empty() && t.front() == '[' && t.back() == ']' && t.size() >= 2) {
                if (inTarget) {
                    flushPendingAt(targetInsertIdx);
                    inTarget = false;
                }
                const std::string sec = profile_detail::toLowerAscii(
                    profile_detail::trim(t.substr(1, t.size() - 2)));
                outLines.push_back(line);
                if (sec == safeSection) {
                    inTarget = true;
                    sectionFound = true;
                    targetInsertIdx = outLines.size();
                }
                continue;
            }
            if (inTarget && !t.empty() && t[0] != ';' && t[0] != '#') {
                const size_t eq = t.find('=');
                if (eq != std::string::npos) {
                    const std::string ck = profile_detail::canonicalizeProfileKey(t.substr(0, eq));
                    auto it = pending.find(ck);
                    if (it != pending.end()) {
                        outLines.push_back(canonicalKeyName[ck] + "=" + it->second);
                        pending.erase(it);
                        targetInsertIdx = outLines.size();
                        continue;
                    }
                    outLines.push_back(line);
                    targetInsertIdx = outLines.size();
                    continue;
                }
            }
            outLines.push_back(line);
        }
        if (inTarget) {
            flushPendingAt(targetInsertIdx);
        }
    }

    if (!sectionFound) {
        if (!outLines.empty() && !profile_detail::trim(outLines.back()).empty()) {
            outLines.emplace_back("");
        }
        outLines.push_back("[" + safeSection + "]");
        for (const auto& [k, v] : kvList) {
            outLines.push_back(k + "=" + v);
        }
    }

    std::string serialized;
    for (const auto& l : outLines) {
        serialized += l;
        serialized += "\r\n";
    }
    return profile_detail::writeAllBytesAtomic(path, serialized);
}

// Helper enforcing precedence: explicit CLI flag > INI value > built-in default.
template <typename T>
inline T resolveSetting(bool cliSet, T cliValue, const std::optional<T>& iniValue, T fallback)
{
    if (cliSet) return cliValue;
    if (iniValue.has_value()) return *iniValue;
    return fallback;
}

} // namespace rot_overlay
