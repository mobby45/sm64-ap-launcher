// Logic without UI: presets (INI), ROM validation, launch command line.
#pragma once
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00  // BCryptHash
#endif
#include <windows.h>
#include <bcrypt.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using std::wstring;

inline wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
inline std::string narrow(const wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
inline wstring trim(const wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n"), b = s.find_last_not_of(L" \t\r\n");
    return a == wstring::npos ? L"" : s.substr(a, b - a + 1);
}
inline std::vector<wstring> split(const wstring& s, wchar_t sep) {
    std::vector<wstring> out;
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); i++)
        if (i == s.size() || s[i] == sep) {
            if (i > start) out.push_back(s.substr(start, i - start));
            start = i + 1;
        }
    return out;
}

// One "key=value" file. Used for presets, settings and Archipelago profiles.
using Ini = std::map<wstring, wstring>;
inline Ini loadIni(const fs::path& p) {
    Ini ini;
    std::ifstream f(p, std::ios::binary);
    std::string line;
    bool first = true;
    while (std::getline(f, line)) {
        if (first && line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);
        first = false;
        wstring w = trim(widen(line));
        size_t eq = w.find(L'=');
        if (w.empty() || w[0] == L'#' || eq == wstring::npos) continue;
        ini[trim(w.substr(0, eq))] = trim(w.substr(eq + 1));
    }
    return ini;
}
// URL of [remote "origin"] in a .git/config (submodules have url= lines too).
inline wstring originUrl(const fs::path& config) {
    std::ifstream f(config);
    std::string line;
    bool origin = false;
    while (std::getline(f, line)) {
        wstring w = trim(widen(line));
        if (!w.empty() && w[0] == L'[') origin = w == L"[remote \"origin\"]";
        else if (origin && w.rfind(L"url", 0) == 0 && w.find(L'=') != wstring::npos) return trim(w.substr(w.find(L'=') + 1));
    }
    return L"";
}
inline bool saveIni(const fs::path& p, const Ini& ini) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    fs::path tmp = p;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        for (auto& [k, v] : ini) f << narrow(k) << '=' << narrow(v) << '\n';
        if (!f.flush()) return false;
    }
    return MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

inline std::string sha1(const std::string& data) {
    BCRYPT_ALG_HANDLE alg;
    unsigned char h[20] = {};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0)) return "";
    BCryptHash(alg, nullptr, 0, (PUCHAR)data.data(), (ULONG)data.size(), h, sizeof h);
    BCryptCloseAlgorithmProvider(alg, 0);
    std::string hex;
    for (unsigned char c : h) { hex += "0123456789abcdef"[c >> 4]; hex += "0123456789abcdef"[c & 15]; }
    return hex;
}

// Empty string = the ROM is a good vanilla dump for this region. Hashes match sm64.us.sha1 / sm64.jp.sha1.
inline wstring checkRom(const fs::path& p, const wstring& region) {
    std::error_code ec;
    if (p.empty()) return L"No " + region + L" ROM selected (Setup tab).";
    if (!fs::is_regular_file(p, ec)) return L"ROM file not found: " + p.wstring();
    if (fs::file_size(p, ec) != 8388608) return L"ROM must be exactly 8 MB (an unzipped SM64 dump).";
    std::ifstream f(p, std::ios::binary);
    std::string d(8388608, 0);
    if (!f.read(d.data(), d.size())) return L"ROM file could not be read.";
    if ((unsigned char)d[0] == 0x37 || (unsigned char)d[0] == 0x40)
        return L"ROM is byte-swapped (.v64/.n64). Convert it to big-endian .z64 first.";
    const char* want = region == L"jp" ? "8a20a5c83d6ceb0f0506cfc9fa20d8f438cafe51"
                                       : "9bef1128717f958171a4afac3ed78ee2bb4e86ce";
    if (sha1(d) != want) return L"Not the unmodified " + region + L" ROM (SHA-1 mismatch). Wrong region or patched ROM?";
    return L"";
}

// Quoting rules of CommandLineToArgvW / the MSVC runtime.
inline wstring quoteArg(const wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == wstring::npos) return a;
    wstring q = L"\"";
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { slashes++; continue; }
        if (c == L'"') q.append(slashes * 2 + 1, L'\\');
        else q.append(slashes, L'\\');
        slashes = 0;
        q += c;
    }
    q.append(slashes * 2, L'\\');
    return q + L"\"";
}

struct ApProfile { wstring server, slot, password, file; };

// Returns an error message, or appends the Archipelago arguments to cmd.
inline wstring apArgs(const ApProfile& p, wstring& cmd) {
    std::error_code ec;
    if (!p.file.empty()) {
        if (!fs::is_regular_file(p.file, ec)) return L"Offline .apsm64ex file not found: " + p.file;
        cmd += L" --sm64ap_file " + quoteArg(p.file);
        return L"";
    }
    if (p.slot.empty()) return L"Enter your slot name (or choose an offline .apsm64ex file).";
    size_t c = p.server.rfind(L':');
    wstring port = c == wstring::npos ? L"" : p.server.substr(c + 1);
    if (c == 0 || port.empty() || port.size() > 5 || port.find_first_not_of(L"0123456789") != wstring::npos ||
        std::stoi(port) < 1 || std::stoi(port) > 65535 || p.server.find(L' ') != wstring::npos)
        return L"Server must look like host:port, for example archipelago.gg:38281.";
    cmd += L" --sm64ap_name " + quoteArg(p.slot) + L" --sm64ap_ip " + quoteArg(p.server);
    if (!p.password.empty()) cmd += L" --sm64ap_passwd " + quoteArg(p.password);
    return L"";
}

// Finds build/<region>_pc/sm64*.exe inside a source checkout.
inline fs::path findGameExe(const fs::path& repo, const wstring& region) {
    std::error_code ec;
    for (fs::directory_iterator it(repo / L"build" / (region + L"_pc"), ec), end; !ec && it != end; it.increment(ec)) {
        wstring n = it->path().filename().wstring();
        if (n.rfind(L"sm64", 0) == 0 && it->path().extension() == L".exe") return it->path();
    }
    return {};
}
