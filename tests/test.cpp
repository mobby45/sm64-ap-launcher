#include "../src/packs.h"
#include <cassert>
#include <cstdio>
#include <shellapi.h>

int main() {
    // quoting must round-trip through the Windows parser
    for (const wchar_t* a : {L"plain", L"two words", L"qu\"ote", L"trail\\", L"sp ace\\", L"a\\\"b", L""}) {
        wstring cmd = L"x.exe " + quoteArg(a);
        int n;
        wchar_t** v = CommandLineToArgvW(cmd.c_str(), &n);
        assert(n == 2 && wstring(v[1]) == a);
        LocalFree(v);
    }
    wstring c;
    assert(apArgs({L"archipelago.gg:38281", L"Mario", L"", L""}, c).empty());
    assert(c == L" --sm64ap_name Mario --sm64ap_ip archipelago.gg:38281");
    for (const wchar_t* bad : {L"", L"host", L"host:", L"host:0", L"host:99999", L"host:12a", L":5", L"a b:5"})
        assert(!apArgs({bad, L"Mario", L"", L""}, c).empty());
    assert(!apArgs({L"h:1", L"", L"", L""}, c).empty());
    assert(!apArgs({L"", L"", L"", L"C:\\nope.apsm64ex"}, c).empty());

    fs::path t = fs::temp_directory_path() / L"sm64l_test";
    fs::remove_all(t);
    Ini in = {{L"name", L"Caf\x00e9 = x"}, {L"flags", L"A=1 B=1"}, {L"dir", L""}};
    assert(saveIni(t / L"p.ini", in) && loadIni(t / L"p.ini") == in);

    std::ofstream(t / L"gitconfig") << "[remote \"origin\"]\n\turl = https://a/b\n[submodule \"x\"]\n\turl = https://c/d\n";
    assert(originUrl(t / L"gitconfig") == L"https://a/b");

    assert(sha1("abc") == "a9993e364706816aba3e25717850c26c9cd0d89d");
    assert(!checkRom(t / L"none.z64", L"us").empty());
    assert(!checkRom(t / L"p.ini", L"us").empty());

    assert(findGameExe(t, L"us").empty());
    fs::create_directories(t / L"build" / L"us_pc");
    std::ofstream(t / L"build" / L"us_pc" / L"sm64.us.f3dex2e.exe") << "x";
    assert(findGameExe(t, L"us").filename() == L"sm64.us.f3dex2e.exe");
    assert(jsonStr(L"a\"\\\n") == L"\"a\\\"\\\\\\n\"");
    assert(releaseAsset("{\"browser_download_url\": \"https://x/y.zip\"},{\"browser_download_url\": \"https://x/p.7z\"}", L".7z") == L"https://x/p.7z");
    assert(releaseAsset("{}", L".7z").empty());

    fs::create_directories(t / L"a" / L"Pack 1" / L"actors");
    assert(findPack(t / L"a").dir == t / L"a" / L"Pack 1" && !findPack(t / L"a").dynos);
    fs::create_directories(t / L"b" / L"ap_checks");
    std::ofstream(t / L"b" / L"ap_checks" / L"star_geo.bin") << "x";
    assert(findPack(t / L"b").dynos && findPack(t / L"b").dir == t / L"b" / L"ap_checks");
    assert(!isCoopdxPack(t / L"b"));
    std::ofstream(t / L"b" / L"ap_checks" / L"coop_geo.bin") << "DYNOSBINxx";
    assert(isCoopdxPack(t / L"b"));
    fs::create_directories(t / L"c" / L"nothing");
    assert(findPack(t / L"c").dir.empty());
    fs::remove_all(t);

    // optional real ROM check: set SM64_ROM_US
    if (const wchar_t* rom = _wgetenv(L"SM64_ROM_US")) {
        assert(checkRom(rom, L"us").empty());
        assert(!checkRom(rom, L"jp").empty());
        puts("real ROM ok");
    }
    puts("all tests passed");
}
