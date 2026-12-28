// Recognising resource / DynOS packs and small web helpers (no UI, unit tested).
#pragma once
#include "core.h"

inline wstring jsonStr(const wstring& s) {
    wstring o = L"\"";
    for (wchar_t c : s) {
        if (c == L'"' || c == L'\\') { o += L'\\'; o += c; }
        else if (c == L'\n') o += L"\\n";
        else if (c < 32) { wchar_t b[8]; swprintf(b, 8, L"\\u%04x", c); o += b; }
        else o += c;
    }
    return o + L"\"";
}

struct PackRoot { fs::path dir; bool dynos; };

// Looks at an extracted archive. A texture pack has gfx/, or the game's actors/levels/textures folders
// (which the game expects under gfx/). Anything holding .bin files is a DynOS pack.
inline PackRoot findPack(fs::path dir) {
    std::error_code ec;
    for (int depth = 0; depth < 4; depth++) {
        for (const wchar_t* n : {L"gfx", L"actors", L"levels", L"textures"})
            if (fs::is_directory(dir / n, ec)) return {dir, false};
        if (fs::is_directory(dir / L"dynos" / L"packs", ec)) { dir = dir / L"dynos" / L"packs"; continue; }
        std::vector<fs::path> entries;
        for (auto& e : fs::directory_iterator(dir, ec)) entries.push_back(e.path());
        if (entries.size() != 1 || !fs::is_directory(entries[0], ec)) break;
        dir = entries[0];
    }
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == L".bin") return {dir, true};
    return {{}, false};
}

// sm64coopdx saves DynOS files in its own format, starting with "DYNOSBIN"; sm64ex cannot load them.
inline bool isCoopdxPack(const fs::path& dir) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != L".bin") continue;
        char head[8] = {};
        std::ifstream(it->path(), std::ios::binary).read(head, 8);
        if (std::string(head, 8) == "DYNOSBIN") return true;
    }
    return false;
}

// First asset of the latest GitHub release whose name ends with ext.
inline wstring releaseAsset(const std::string& json, const wstring& ext) {
    const std::string key = "\"browser_download_url\":";
    for (size_t p = 0; (p = json.find(key, p)) != std::string::npos; p += key.size()) {
        size_t a = json.find('"', p + key.size()), b = a == std::string::npos ? a : json.find('"', a + 1);
        if (b == std::string::npos) break;
        wstring url = widen(json.substr(a + 1, b - a - 1));
        if (url.rfind(L"https://", 0) == 0 && url.size() > ext.size() &&
            url.compare(url.size() - ext.size(), ext.size(), ext) == 0)
            return url;
    }
    return L"";
}
