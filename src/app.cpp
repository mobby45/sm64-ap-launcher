// SM64 Launcher: WebView2 front end. Build jobs run in MSYS2 bash; the game is started directly.
#include "packs.h"
#include "scripts.h"
#include <sstream>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <wrl.h>
#include <algorithm>
#include <atomic>
#include <functional>
#include <set>
#include <thread>
#include "WebView2.h"

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

enum { WM_UIMSG = WM_APP + 1, WM_POST, WM_JOBDONE };

static HWND hwnd;
static ComPtr<ICoreWebView2Controller> controller;
static ComPtr<ICoreWebView2> web;
static fs::path appDir, dataDir;
static wstring current;            // preset id (file stem)
static std::set<wstring> extraPatches;
static HANDLE jobObject, game;
static std::atomic<bool> cancelled;
static bool busy;
static Ini form;                   // last values received from the page

// ---------- page messages ----------
static void post(const wstring& json) { if (web) web->PostWebMessageAsJson(json.c_str()); }
// Safe from worker threads.
static void postLater(const wstring& json) { PostMessageW(hwnd, WM_POST, 0, (LPARAM) new wstring(json)); }
static wstring logJson(const wstring& s) { return L"{\"type\":\"log\",\"text\":" + jsonStr(s) + L"}"; }
static void status(const wstring& s, const wchar_t* level = L"") {
    post(L"{\"type\":\"status\",\"level\":\"" + wstring(level) + L"\",\"text\":" + jsonStr(s) + L"}");
    post(logJson(s + L"\n"));
}
static void bad(const wstring& s) { status(s, L"bad"); }
static void good(const wstring& s) { status(s, L"good"); }
static bool ask(const wstring& s) {
    return MessageBoxW(hwnd, s.c_str(), L"SM64 Launcher", MB_YESNO | MB_ICONQUESTION) == IDYES;
}

static wstring pickFile(const wchar_t* filter) {
    wchar_t buf[MAX_PATH * 4] = L"";
    OPENFILENAMEW o = {sizeof o};
    o.hwndOwner = hwnd;
    o.lpstrFilter = filter;
    o.lpstrFile = buf;
    o.nMaxFile = MAX_PATH * 4;
    o.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&o) ? buf : L"";
}
static wstring saveAs(const wstring& name, const wchar_t* filter, const wchar_t* ext) {
    wchar_t buf[MAX_PATH * 4] = L"";
    wcsncpy_s(buf, name.c_str(), _TRUNCATE);
    OPENFILENAMEW o = {sizeof o};
    o.hwndOwner = hwnd;
    o.lpstrFilter = filter;
    o.lpstrFile = buf;
    o.nMaxFile = MAX_PATH * 4;
    o.lpstrDefExt = ext;
    o.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
    return GetSaveFileNameW(&o) ? buf : L"";
}
static wstring pickFolder(const wchar_t* title) {
    BROWSEINFOW b = {hwnd, nullptr, nullptr, title, BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE};
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&b);
    if (!id) return L"";
    wchar_t buf[MAX_PATH] = L"";
    SHGetPathFromIDListW(id, buf);
    CoTaskMemFree(id);
    return buf;
}

// Passwords are stored encrypted for the current Windows user (DPAPI).
static wstring protect(const wstring& in, bool encrypt) {
    if (in.empty()) return L"";
    std::string raw;
    if (encrypt) raw = narrow(in);
    else
        for (size_t i = 0; i + 1 < in.size(); i += 2)
            raw += (char)wcstoul(in.substr(i, 2).c_str(), nullptr, 16);
    DATA_BLOB src = {(DWORD)raw.size(), (BYTE*)raw.data()}, dst = {};
    BOOL ok = encrypt ? CryptProtectData(&src, nullptr, nullptr, nullptr, nullptr, 0, &dst)
                      : CryptUnprotectData(&src, nullptr, nullptr, nullptr, nullptr, 0, &dst);
    if (!ok) return L"";
    std::string out((char*)dst.pbData, dst.cbData);
    LocalFree(dst.pbData);
    if (!encrypt) return widen(out);
    wstring hex;
    for (unsigned char c : out) { hex += L"0123456789abcdef"[c >> 4]; hex += L"0123456789abcdef"[c & 15]; }
    return hex;
}

// ---------- settings, presets, profiles ----------
static fs::path settingsFile() { return dataDir / L"settings.ini"; }
static fs::path presetFile(const wstring& id) { return dataDir / L"presets" / (id + L".ini"); }
static Ini preset() { return current.empty() ? Ini() : loadIni(presetFile(current)); }
static Ini settings() { return loadIni(settingsFile()); }
static bool adopted() { return preset()[L"adopted"] == L"1"; }
static bool exeKind() { return preset()[L"kind"] == L"exe"; }
static wstring region(Ini& p) { return p[L"region"] == L"jp" ? L"jp" : L"us"; }

// Relative folders are relative to the launcher, so the whole folder can be moved.
static fs::path buildDir() {
    wstring d = preset()[L"dir"];
    if (d.empty()) d = L"builds\\" + current;
    fs::path p(d);
    return (p.is_absolute() ? p : appDir / p).lexically_normal();
}
static fs::path gameExeOf(const wstring& id) {
    Ini p = loadIni(presetFile(id));
    if (p[L"kind"] == L"exe") return p[L"exe"];
    fs::path d = p[L"dir"].empty() ? fs::path(L"builds") / id : fs::path(p[L"dir"]);
    return findGameExe(d.is_absolute() ? d : appDir / d, region(p));
}
static fs::path gameExe() { return current.empty() ? fs::path() : gameExeOf(current); }
static bool present(const fs::path& p) { std::error_code ec; return !p.empty() && fs::exists(p, ec); }

static std::vector<fs::path> iniFiles(const fs::path& dir) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec))
        if (e.path().extension() == L".ini") out.push_back(e.path());
    std::sort(out.begin(), out.end());
    return out;
}
static fs::path newPresetPath(const wstring& base) {
    wstring id;
    for (wchar_t c : base) id += iswalnum(c) || c == L'-' ? c : L'_';
    if (id.empty()) id = L"preset";
    fs::path p = presetFile(id);
    for (int i = 2; present(p); i++) p = presetFile(id + L"_" + std::to_wstring(i));
    return p;
}

// Registers an existing build folder. Nothing inside it is written.
static wstring adoptBuild(const fs::path& dir) {
    wstring reg = !findGameExe(dir, L"us").empty() ? L"us" : !findGameExe(dir, L"jp").empty() ? L"jp" : L"";
    if (reg.empty()) return L"";
    std::ifstream head(dir / L".git" / L"HEAD");
    std::string ref;
    std::getline(head, ref);
    size_t slash = ref.find("refs/heads/");
    Ini p = {{L"name", dir.filename().wstring() + L" (existing)"}, {L"kind", L"source"}, {L"adopted", L"1"},
             {L"repo", originUrl(dir / L".git" / L"config")},
             {L"branch", slash == std::string::npos ? L"" : widen(ref.substr(slash + 11))},
             {L"region", reg}, {L"dir", dir.wstring()}, {L"ap", present(dir / L"lib" / L"APCpp") ? L"1" : L"0"}};
    fs::path file = newPresetPath(L"0_" + dir.filename().wstring());
    return saveIni(file, p) ? file.stem().wstring() : L"";
}

static fs::path profileFile(const wstring& name) {
    wstring id;
    for (wchar_t c : name) id += wcschr(L"\\/:*?\"<>|.", c) ? L'_' : c;
    return dataDir / L"profiles" / (id + L".ini");
}

// Writes what the page shows into the preset and the settings.
static void saveForm() {
    if (form.count(L"msys")) {
        Ini s = settings();
        s[L"msys"] = form[L"msys"];
        s[L"rom_us"] = form[L"us"];
        s[L"rom_jp"] = form[L"jp"];
        s[L"last"] = current;
        s[L"profile"] = form[L"profile"];
        s[L"priority"] = form[L"priority"];
        if (!saveIni(settingsFile(), s)) bad(L"Could not save settings in " + dataDir.wstring());
    }
    if (current.empty() || !form.count(L"name")) return;
    Ini p = preset();
    // Unticked patches stay listed.
    wstring off;
    auto ticked = split(form[L"patches"], L'|');
    for (auto& x : split(p[L"patches"] + L"|" + p[L"optional"], L'|'))
        if (std::find(ticked.begin(), ticked.end(), x) == ticked.end()) off += (off.empty() ? L"" : L"|") + x;
    p[L"optional"] = off;
    p[L"order"] = form[L"order"];
    for (const wchar_t* k : {L"repo", L"branch", L"region", L"dir", L"exe", L"flags", L"args", L"patches"})
        p[k] = form[k];
    p[L"name"] = form[L"name"].empty() ? current : form[L"name"];
    if (!saveIni(presetFile(current), p)) bad(L"Could not write the preset file.");
}

// ---------- page state ----------
static wstring q(const wchar_t* key, const wstring& v) { return jsonStr(key) + L":" + jsonStr(v); }
static wstring b(const wchar_t* key, bool v) { return jsonStr(key) + L":" + (v ? L"true" : L"false"); }
static wstring join(const std::vector<wstring>& v) {
    wstring s;
    for (auto& x : v) s += (s.empty() ? L"" : L",") + x;
    return s;
}

static std::vector<wstring> packItems() {
    std::vector<wstring> out;
    fs::path exe = gameExe();
    if (!present(exe)) return out;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(exe.parent_path() / L"res", ec)) {
        wstring n = e.path().filename().wstring();
        bool on = e.path().extension() == L".zip", off = e.path().extension() == L".off";
        if ((!on && !off) || n.rfind(L"base", 0) == 0) continue;
        out.push_back(L"{" + q(L"path", e.path().wstring()) + L"," + q(L"name", n.substr(0, n.find(L".zip"))) + L"," +
                      b(L"on", on) + L"," + b(L"dynos", false) + L"}");
    }
    // The game only reads dynos\packs: an unticked DynOS pack waits in dynos\off.
    for (bool on : {true, false}) {
        ec.clear();
        for (auto& e : fs::directory_iterator(exe.parent_path() / L"dynos" / (on ? L"packs" : L"off"), ec))
            if (e.is_directory(ec))
                out.push_back(L"{" + q(L"path", e.path().wstring()) + L"," + q(L"name", e.path().filename().wstring()) + L"," +
                              b(L"on", on) + L"," + b(L"dynos", true) + L"}");
    }
    return out;
}

// A preset's own picture, launcher\images\<id>.png|jpg, as a data URI. Empty = the page draws the default.
static wstring presetImage(const wstring& id) {
    for (const wchar_t* ext : {L".png", L".jpg"}) {
        std::ifstream f(dataDir / L"images" / (id + ext), std::ios::binary);
        if (!f) continue;
        std::string data(std::istreambuf_iterator<char>(f), {});
        DWORD n = 0;
        CryptBinaryToStringW((const BYTE*)data.data(), (DWORD)data.size(), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &n);
        if (!n) return L"";
        wstring out(n, 0);
        CryptBinaryToStringW((const BYTE*)data.data(), (DWORD)data.size(), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &n);
        out.resize(n);
        return (wcscmp(ext, L".png") ? L"data:image/jpeg;base64," : L"data:image/png;base64,") + out;
    }
    return L"";
}

// Downloaded patches that apply to this preset's game code, one folder per repository and branch.
static fs::path patchDir(Ini& p) {
    return dataDir / L"patches" / L"compatible" /
           (fs::path(p[L"repo"]).parent_path().filename().wstring() + L"-" + p[L"branch"]);
}

// The sm64ex config every build shares. "precache false" loads textures when first shown, not at launch.
// shortcut: ignores --savepath / --configfile in launch options; read them here if someone uses those.
static fs::path gameConfig() {
    wchar_t appData[MAX_PATH] = {};
    GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
    return fs::path(appData) / L"sm64ex" / L"sm64config.txt";
}
static std::vector<std::string> configLines() {
    std::vector<std::string> out;
    std::ifstream f(gameConfig());
    for (std::string line; std::getline(f, line);) out.push_back(line);
    return out;
}
static bool fastStart() {
    for (auto& l : configLines())
        if (l.rfind("precache false", 0) == 0) return true;
    return false;
}
static bool setFastStart(bool on) {
    auto lines = configLines();
    std::error_code ec;
    if (lines.empty() && fs::exists(gameConfig(), ec) && fs::file_size(gameConfig(), ec)) return false;  // unreadable
    std::string value = on ? "precache false" : "precache true";
    bool found = false;
    for (auto& l : lines)
        if (l.rfind("precache ", 0) == 0) l = value, found = true;
    if (!found) lines.push_back(value);
    fs::create_directories(gameConfig().parent_path(), ec);
    std::ofstream f(gameConfig(), std::ios::trunc);
    for (auto& l : lines) f << l << '\n';
    return (bool)f.flush();
}

static void sendState() {
    Ini p = preset(), s = settings();
    std::vector<wstring> presets, templates, profiles, patches, catalog;
    for (auto& f : iniFiles(dataDir / L"templates"))
        {
        Ini t = loadIni(f);
        templates.push_back(L"{" + q(L"id", f.stem().wstring()) + L"," + q(L"name", t[L"name"]) + L"," + q(L"repo", t[L"repo"]) + L"}");
    }
    for (auto& f : iniFiles(dataDir / L"presets")) {
        Ini x = loadIni(f);
        presets.push_back(L"{" + q(L"id", f.stem().wstring()) + L"," + q(L"name", x[L"name"]) + L"," +
                          q(L"image", presetImage(f.stem().wstring())) + L"," + b(L"ready", present(gameExeOf(f.stem().wstring()))) + L"}");
    }
    for (auto& f : iniFiles(dataDir / L"profiles")) profiles.push_back(jsonStr(f.stem().wstring()));

    std::vector<wstring> seen;
    std::map<wstring, wstring> marks;  // patch path -> what is wrong with it
    {
        std::ifstream f(dataDir / L"cache" / (L"marks-" + patchDir(p).filename().wstring() + L".txt"));
        for (std::string line; std::getline(f, line);) {
            wstring w = widen(line);
            size_t bar = w.find(L'|');
            if (bar != wstring::npos) marks[w.substr(0, bar)] = trim(w.substr(bar + 1));
        }
        std::ifstream broken(patchDir(p) / L"broken.txt");
        for (std::string line; std::getline(broken, line);)
            marks[(patchDir(p) / trim(widen(line))).wstring()] = L"Does not fit the current game version";
    }
    auto addPatch = [&](const wstring& path, bool on) {
        wstring name = fs::path(path).filename().wstring();
        // Already listed from somewhere else: ticking both would apply it twice.
        if (std::find(seen.begin(), seen.end(), name) != seen.end()) return;
        seen.push_back(name);
        patches.push_back(L"{" + q(L"path", path) + L"," + q(L"note", marks[path]) + L"," + b(L"on", on) + L"}");
    };
    auto ticked = split(p[L"patches"], L'|');
    auto isOn = [&](const wstring& x) { return std::find(ticked.begin(), ticked.end(), x) != ticked.end(); };
    for (auto& x : split(p[L"order"], L'|')) addPatch(x, isOn(x));
    for (auto& x : ticked) addPatch(x, true);
    for (auto& x : split(p[L"optional"], L'|')) addPatch(x, false);
    for (auto& x : extraPatches) addPatch(x, false);
    std::error_code ec;
    // Patches shipped with the launcher for this repository and branch.
    for (auto& e : fs::directory_iterator(dataDir / L"bundled" / patchDir(p).filename(), ec))
        if (e.path().extension() == L".patch") addPatch(e.path().wstring(), false);
    ec.clear();
    for (fs::recursive_directory_iterator it(dataDir / L"patches", ec), end; !ec && it != end; it.increment(ec))
        // Older full downloads and other versions' folders stay hidden.
        if (it->is_directory(ec) && (present(it->path() / L".git") ||
            (it.depth() == 1 && it->path().parent_path().filename() == L"compatible" && it->path() != patchDir(p))))
            it.disable_recursion_pending();
        else if (it->path().extension() == L".patch") addPatch(it->path().wstring(), false);

    for (auto& f : iniFiles(dataDir / L"catalog")) {
        Ini x = loadIni(f);
        catalog.push_back(L"{" + q(L"id", f.stem().wstring()) + L"," + q(L"name", x[L"name"]) + L"," + q(L"note", x[L"note"]) + L"," + q(L"repo", x[L"repo"]) + L"," +
                          q(L"ext", x[L"ext"]) + L"," + q(L"file", x[L"file"]) + L"}");
    }

    Ini prof = loadIni(profileFile(s[L"profile"]));
    std::vector<wstring> fields = {
        q(L"name", p[L"name"]), q(L"repo", p[L"repo"]), q(L"branch", p[L"branch"]), q(L"region", region(p)),
        q(L"dir", p[L"dir"]), q(L"exe", p[L"exe"]), q(L"flags", p[L"flags"]), q(L"args", p[L"args"]),
        q(L"msys", s[L"msys"]), q(L"us", s[L"rom_us"]), q(L"jp", s[L"rom_jp"]), q(L"profile", s[L"profile"]), q(L"priority", s[L"priority"])};
    // Connection fields: keep what is typed, fill from the saved profile otherwise.
    for (const wchar_t* k : {L"server", L"slot", L"password", L"file"}) {
        wstring v = form.count(k) ? form[k]
                  : wcscmp(k, L"password") ? prof[k] : protect(prof[k], false);
        fields.push_back(q(k, v));
    }
    post(L"{\"type\":\"state\"," + q(L"current", current) + L"," + q(L"kind", p[L"kind"] == L"exe" ? L"exe" : L"source") + L"," +
         b(L"ap", p[L"ap"] == L"1") + L"," + b(L"adopted", p[L"adopted"] == L"1") + L"," + b(L"fast", fastStart()) + L"," + b(L"busy", busy) +
         L",\"templates\":[" + join(templates) + L"],\"presets\":[" + join(presets) + L"],\"profiles\":[" + join(profiles) + L"],\"patches\":[" + join(patches) +
         L"],\"packs\":[" + join(packItems()) + L"],\"catalog\":[" + join(catalog) + L"],\"fields\":{" + join(fields) + L"}}");
}

static void describe() {
    if (current.empty()) status(L"");
    else if (present(gameExe())) good(L"Ready to play.");
    else if (exeKind()) status(L"Choose the game .exe on the Build tab.");
    else status(L"Not installed yet. Open the Build tab and click Install / Rebuild.");
}
static void select(const wstring& id) {
    current = id;
    extraPatches.clear();
    Ini s = settings();
    s[L"last"] = current;
    saveIni(settingsFile(), s);
    sendState();
    describe();
}
static void selectFirst() {
    auto all = iniFiles(dataDir / L"presets");
    select(all.empty() ? L"" : all[0].stem().wstring());
}

// ---------- jobs ----------
// Runs one command inside the current job object, streaming its output to the log.
static DWORD run(const wstring& cmdline, std::string* capture = nullptr) {
    if (cancelled) return 1223;
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return 1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si = {sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi = {};
    wstring cmd = cmdline;
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                             nullptr, appDir.c_str(), &si, &pi);
    CloseHandle(wr);
    CloseHandle(nul);
    if (!ok) { CloseHandle(rd); postLater(logJson(L"Could not start: " + cmdline + L"\n")); return 1; }
    // The job object lets Cancel (and closing the launcher) kill git/make/gcc too.
    AssignProcessToJobObject(jobObject, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    char buf[4096];
    DWORD n;
    std::string pending;
    while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) {
        if (capture) { capture->append(buf, n); continue; }
        pending.append(buf, n);
        size_t cut = pending.find_last_of("\r\n");
        if (cut == std::string::npos) continue;
        std::string out = pending.substr(0, cut + 1);
        for (char& c : out) if (c == '\r') c = '\n';
        postLater(logJson(widen(out)));
        pending.erase(0, cut + 1);
    }
    if (!pending.empty()) postLater(logJson(widen(pending) + L"\n"));
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    return cancelled ? 1223 : code;
}

struct JobResult { wstring text; const wchar_t* level; };
static void startJob(const wstring& title, std::function<JobResult()> work) {
    jobObject = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(jobObject, JobObjectExtendedLimitInformation, &li, sizeof li);
    bool priority = settings()[L"priority"] == L"1", refused = false;
    if (priority) {
        li.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PRIORITY_CLASS;
        li.BasicLimitInformation.PriorityClass = ABOVE_NORMAL_PRIORITY_CLASS;
        refused = !SetInformationJobObject(jobObject, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    cancelled = false;
    busy = true;
    sendState();
    status(title);
    if (refused) post(logJson(L"Windows refused the higher priority (error " + std::to_wstring(GetLastError()) + L").\n"));
    std::thread([work] {
        JobResult r;
        try { r = work(); }
        catch (const std::exception& e) { r = {L"Failed: " + widen(e.what()), L"bad"}; }
        if (cancelled) r = {L"Cancelled.", L""};
        PostMessageW(hwnd, WM_JOBDONE, 0, (LPARAM) new JobResult(r));
    }).detach();
}

static fs::path msysBash() { return fs::path(settings()[L"msys"]) / L"usr" / L"bin" / L"bash.exe"; }

// Returns false (with a message) if MSYS2 is not there. All user values go through the environment.
static bool prepareBash(int script, fs::path& file) {
    if (!present(msysBash())) {
        bad(L"MSYS2 not found. Install it from https://www.msys2.org then set its folder on the Setup tab.");
        return false;
    }
    SetEnvironmentVariableW(L"MSYSTEM", L"MINGW64");
    SetEnvironmentVariableW(L"CHERE_INVOKING", L"1");
    SetEnvironmentVariableW(L"GIT_TERMINAL_PROMPT", L"0");
    SetEnvironmentVariableW(L"L_PACKAGES", PACKAGES);
    file = dataDir / L"job.sh";
    std::error_code ec;
    fs::create_directories(dataDir, ec);
    std::ofstream f(file, std::ios::binary | std::ios::trunc);
    f << SCRIPTS[script];
    if (!f.flush()) { bad(L"Cannot write " + file.wstring()); return false; }
    return true;
}
static DWORD bash(const fs::path& script) {
    return run(quoteArg(msysBash().wstring()) + L" -l " + quoteArg(script.generic_wstring()));
}

// What Install / Rebuild is about to do. Mirrors the checks of the build script.
static wstring buildKind(const fs::path& dir, const std::string& base, const std::string& key, const wstring& patches) {
    auto line = [](std::ifstream& f) { std::string l; std::getline(f, l); while (!l.empty() && l.back() == '\r') l.pop_back(); return l; };
    std::ifstream stamp(dir / L".git" / L"sm64launcher-stamp"), pstamp(dir / L".git" / L"sm64launcher-patches");
    const wstring all = L" Everything is compiled, which takes a while.";
    if (!exists(dir / L".git")) return L"First build of this preset." + all;
    if (!stamp || line(stamp) != sha1(base)) return L"Repository, branch, region or build options changed." + all;
    if (!pstamp) return L"This build cannot be updated in place." + all;
    std::string built = line(pstamp);
    std::vector<std::string> before, after;
    for (std::string l; !(l = line(pstamp)).empty();) before.push_back(l.substr(0, 40));
    for (auto& x : split(patches, L'|')) {
        std::ifstream f(fs::path(x), std::ios::binary);
        if (!fs::path(x).is_absolute()) continue;
        std::string text(std::istreambuf_iterator<char>(f), {});
        if (("\n" + text).find("\ndiff --git a/Makefile ") != std::string::npos) after.push_back(sha1(text));
    }
    if (before != after) return L"A patch that edits the Makefile was added or removed." + all;
    if (built != sha1(key)) return L"Patches changed: only the affected files are recompiled.";
    return L"Same settings: only what changed upstream is recompiled.";
}

// Some patches only work with another one (launcher\requires.ini). Empty = nothing is missing.
static wstring missingDependency(Ini& p) {
    if (region(p) != L"us") return L"";
    for (auto& [patch, needed] : loadIni(dataDir / L"requires.ini")) {
        bool has = false, found = false;
        for (auto& x : split(p[L"patches"], L'|')) {
            has |= fs::path(x).filename() == patch;
            found |= fs::path(x).filename() == needed;
        }
        if (has && !found) return L"Patch " + patch + L" also needs " + needed + L". Tick it too.";
    }
    return L"";
}

static void build() {
    Ini p = preset(), s = settings();
    if (current.empty() || adopted() || exeKind()) return;
    if (p[L"repo"].empty()) { bad(L"Enter a repository URL."); return; }
    fs::path dir = buildDir(), rom = s[region(p) == L"jp" ? L"rom_jp" : L"rom_us"];
    if (dir.wstring().find(L' ') != wstring::npos) {
        bad(L"The build folder must not contain spaces (the SM64 Makefile breaks). Change Folder.");
        return;
    }
    wstring err = checkRom(rom, region(p));
    if (!err.empty()) { bad(err); post(L"{\"type\":\"tab\",\"tab\":\"setup\"}"); return; }
    std::error_code ec;
    if (present(dir) && !fs::is_empty(dir, ec) && !present(dir / L".git")) {
        bad(L"That folder is not empty and is not a source build. Choose another Folder.");
        return;
    }
    wstring patches = p[L"patches"];
    for (auto& x : split(patches, L'|'))
        if (fs::path(x).is_absolute() && !present(x)) { bad(L"Patch file not found: " + x); return; }
    if (wstring m = missingDependency(p); !m.empty()) { bad(m); return; }
    // A change of the first key forces a clean build; a change of patches is applied to the existing one.
    std::string base = narrow(p[L"repo"] + L"\n" + p[L"branch"] + L"\n" + region(p) + L"\n" + p[L"flags"]);
    std::string key = narrow(patches);
    for (auto& x : split(patches, L'|')) {
        std::ifstream f(fs::path(x), std::ios::binary);
        if (fs::path(x).is_absolute()) key.append(std::istreambuf_iterator<char>(f), {});
    }
    fs::path script;
    if (!prepareBash(0, script)) return;
    if (!ask(L"Download and compile into:\n" + dir.wstring() + L"\n\n" + buildKind(dir, base, key, patches) +
             L"\n\nPatches and repositories run code on your PC. Only use ones you trust. Continue?"))
        return;
    SetEnvironmentVariableW(L"L_ICON", (dataDir / L"game.ico").c_str());
    SetEnvironmentVariableW(L"L_SETICON", (dataDir / L"seticon.py").c_str());
    SetEnvironmentVariableW(L"L_DIR", dir.c_str());
    SetEnvironmentVariableW(L"L_REPO", p[L"repo"].c_str());
    SetEnvironmentVariableW(L"L_BRANCH", p[L"branch"].c_str());
    SetEnvironmentVariableW(L"L_REGION", region(p).c_str());
    SetEnvironmentVariableW(L"L_ROM_US", checkRom(s[L"rom_us"], L"us").empty() ? s[L"rom_us"].c_str() : L"");
    SetEnvironmentVariableW(L"L_ROM_JP", checkRom(s[L"rom_jp"], L"jp").empty() ? s[L"rom_jp"].c_str() : L"");
    SetEnvironmentVariableW(L"L_FLAGS", p[L"flags"].c_str());
    SetEnvironmentVariableW(L"L_PATCHES", patches.c_str());
    SetEnvironmentVariableW(L"L_KEY", widen(sha1(base)).c_str());
    SetEnvironmentVariableW(L"L_PKEY", widen(sha1(key)).c_str());
    startJob(L"Building " + p[L"name"] + L"...", [script]() -> JobResult {
        DWORD code = bash(script);
        if (code == 0) return {L"Build finished. Ready to play.", L"good"};
        return {code == 3 ? L"A patch did not apply; see the log."
              : code == 4 ? L"Close the game, then build again."
              : code == 6 ? L"JP ROM missing: a patch needs it. Select it on the Setup tab, then build again."
              : L"Build failed; see the log. Check requirements and your internet connection.", L"bad"};
    });
}

// Folders the script set aside next to the build: <dir>.old-<date> and an interrupted <dir>.launcher-tmp.
// Folders left beside a build folder by earlier builds.
static std::vector<fs::path> oldBuilds(const fs::path& dir) {
    wstring name = dir.filename().wstring();
    std::vector<fs::path> out;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir.parent_path(), ec)) {
        wstring n = e.path().filename().wstring();
        if (!name.empty() && e.is_directory(ec) && !e.is_symlink(ec) &&
            (n.rfind(name + L".old-", 0) == 0 || n.rfind(name + L".launcher-tmp", 0) == 0))
            out.push_back(e.path());
    }
    return out;
}

static wstring listWithSize(const std::vector<fs::path>& dirs) {
    uintmax_t bytes = 0;
    wstring list;
    std::error_code ec;
    for (auto& d : dirs) {
        list += L"\n" + d.wstring();
        for (fs::recursive_directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec))
            if (it->is_regular_file(ec)) bytes += it->file_size(ec);
        ec.clear();
    }
    return L"(" + std::to_wstring(bytes >> 20) + L" MB)? This cannot be undone.\n" + list;
}

static void deleteFolders(const std::vector<fs::path>& dirs, const wstring& done) {
    startJob(L"Deleting...", [dirs, done]() -> JobResult {
        bool failed = false;
        for (auto& d : dirs) {
            std::error_code ec;
            // Git marks its object files read-only, which blocks deletion.
            for (fs::recursive_directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec))
                SetFileAttributesW(it->path().c_str(), FILE_ATTRIBUTE_NORMAL);
            ec.clear();
            fs::remove_all(d, ec);
            failed |= (bool)ec;
        }
        if (failed) return {L"Some files could not be deleted (close the game).", L"bad"};
        return {done, L"good"};
    });
}

static void cleanOld() {
    if (current.empty() || adopted() || exeKind()) return;
    auto old = oldBuilds(buildDir());
    if (old.empty()) { good(L"No old builds to delete."); return; }
    if (ask(L"Permanently delete these old builds " + listWithSize(old))) deleteFolders(old, L"Old builds deleted.");
}

// Remove a preset together with what the launcher built for it. Folders it did not make stay.
static void removePreset() {
    std::error_code ec;
    std::vector<fs::path> dirs;
    if (!adopted() && !exeKind()) {
        fs::path dir = buildDir();
        bool ours = preset()[L"dir"].empty() || present(dir / L".git" / L"sm64launcher-stamp");
        for (auto& f : iniFiles(dataDir / L"presets")) {  // never a folder another preset uses
            if (f.stem().wstring() == current) continue;
            Ini o = loadIni(f);
            fs::path d = o[L"dir"].empty() ? fs::path(L"builds") / f.stem() : fs::path(o[L"dir"]);
            if (fs::equivalent(d.is_absolute() ? d : appDir / d, dir, ec)) ours = false;
        }
        if (ours) {
            dirs = oldBuilds(dir);
            if (present(dir)) dirs.insert(dirs.begin(), dir);
        }
    }
    if (!dirs.empty() && game) { bad(L"Close the game first."); return; }
    if (!ask(dirs.empty() ? wstring(L"Remove this preset from the list?\nNo files are deleted.")
                          : L"Remove this preset and permanently delete its build folders " + listWithSize(dirs)))
        return;
    fs::remove(presetFile(current), ec);
    form.clear();
    selectFirst();
    if (!dirs.empty()) deleteFolders(dirs, L"Preset and build folders deleted.");
}

static void checkUpdate() {
    Ini p = preset();
    if (!present(buildDir() / L".git")) { bad(L"Nothing installed to compare with."); return; }
    if (p[L"repo"].empty() || p[L"branch"].empty()) { bad(L"Set Repository and Branch first."); return; }
    fs::path script;
    if (!prepareBash(1, script)) return;
    SetEnvironmentVariableW(L"L_DIR", buildDir().c_str());
    SetEnvironmentVariableW(L"L_REPO", p[L"repo"].c_str());
    SetEnvironmentVariableW(L"L_BRANCH", p[L"branch"].c_str());
    bool locked = adopted();
    startJob(L"Checking for updates...", [script, locked]() -> JobResult {
        DWORD code = bash(script);
        if (code == 0) return {L"Up to date.", L"good"};
        if (code != 10) return {L"Update check failed; see the log.", L"bad"};
        return {locked ? L"Update available. This build is protected: Duplicate the preset to install it separately."
                       : L"Update available. Click Install / Rebuild.", L""};
    });
}

static void requirements(bool install) {
    fs::path script;
    if (!prepareBash(install ? 3 : 2, script)) return;
    if (install && !ask(L"Download and install the build packages with MSYS2 pacman?")) return;
    startJob(install ? L"Installing packages..." : L"Checking requirements...", [script]() -> JobResult {
        DWORD code = bash(script);
        if (code == 0) return {L"Requirements OK.", L"good"};
        return {code == 5 ? L"Packages are missing. Click Install missing packages." : L"Package step failed; see the log.", L"bad"};
    });
}

static void getPatches() {
    wstring repo = preset()[L"patch_repo"];
    if (repo.empty()) { bad(L"This preset has no patch repository. Add patch_repo=<git URL> to its .ini file."); return; }
    fs::path script;
    Ini p = preset();
    if (p[L"repo"].empty() || p[L"branch"].empty()) { bad(L"Set Repository and Branch first."); return; }
    if (!prepareBash(4, script)) return;
    if (!ask(L"Download patches from:\n" + repo + L"\n\nPatches change the game code you compile. Continue?")) return;
    SetEnvironmentVariableW(L"L_REPO", repo.c_str());
    SetEnvironmentVariableW(L"L_DIR", patchDir(p).c_str());
    SetEnvironmentVariableW(L"L_CACHE", (dataDir / L"cache").c_str());
    SetEnvironmentVariableW(L"L_GAME", p[L"repo"].c_str());
    SetEnvironmentVariableW(L"L_BRANCH", p[L"branch"].c_str());
    SetEnvironmentVariableW(L"L_PREF", p[L"patch_branch"].c_str());
    startJob(L"Downloading patches...", [script]() -> JobResult {
        if (bash(script)) return {L"Patch download failed; see the log.", L"bad"};
        return {L"Only the patches that fit this version are listed. Tick the ones you want.", L"good"};
    });
}

static void checkPatches() {
    Ini p = preset();
    if (p[L"repo"].empty() || p[L"branch"].empty()) { bad(L"Set Repository and Branch first."); return; }
    if (p[L"patches"].empty()) { bad(L"Tick some patches first."); return; }
    if (wstring m = missingDependency(p); !m.empty()) { bad(m); return; }
    fs::path script;
    if (!prepareBash(5, script)) return;
    SetEnvironmentVariableW(L"L_CACHE", (dataDir / L"cache").c_str());
    SetEnvironmentVariableW(L"L_KEY", patchDir(p).filename().c_str());
    SetEnvironmentVariableW(L"L_GAME", p[L"repo"].c_str());
    SetEnvironmentVariableW(L"L_BRANCH", p[L"branch"].c_str());
    SetEnvironmentVariableW(L"L_PATCHES", p[L"patches"].c_str());
    startJob(L"Testing the ticked patches together...", [script]() -> JobResult {
        DWORD code = bash(script);
        if (code == 0) return {L"The ticked patches apply together.", L"good"};
        return {code == 3 ? L"Some ticked patches conflict; see the CONFLICT lines in the log." : L"Test failed; see the log.", L"bad"};
    });
}

// ---------- packs ----------
static wstring systemExe(const wchar_t* name) {
    wchar_t dir[MAX_PATH];
    GetSystemDirectoryW(dir, MAX_PATH);
    return quoteArg((fs::path(dir) / name).wstring());
}

// Installs an archive or folder into the game's res\ or dynos\packs\. Runs on the job thread.
static JobResult installPack(fs::path src, const fs::path& gameDir, const fs::path& work, bool sm64ex) {
    std::error_code ec;
    fs::path root = src;
    wstring name = src.stem().wstring();
    if (!fs::is_directory(src, ec)) {
        root = work / L"x";
        fs::create_directories(root, ec);
        postLater(logJson(L"Extracting " + src.filename().wstring() + L"...\n"));
        if (run(systemExe(L"tar.exe") + L" -xf " + quoteArg(src.wstring()) + L" -C " + quoteArg(root.wstring())))
            return {L"Could not extract the archive.", L"bad"};
    }
    PackRoot found = findPack(root);
    if (found.dir.empty()) return {L"Not recognised: no gfx, actors, levels or textures folder and no DynOS .bin files.", L"bad"};
    if (found.dynos) {
        if (sm64ex && isCoopdxPack(found.dir)) return {L"This is a sm64coopdx DynOS pack: it does not work on this build.", L"bad"};
        if (found.dir != root) name = found.dir.filename().wstring();
        fs::path dest = gameDir / L"dynos" / L"packs" / name;
        if (fs::exists(dest, ec)) return {L"Already installed: " + name, L"bad"};
        fs::create_directories(dest.parent_path(), ec);
        fs::copy(found.dir, dest, fs::copy_options::recursive, ec);
        if (ec) return {L"Copy failed: " + widen(ec.message()), L"bad"};
        return {L"DynOS pack installed: " + name + L". Turn it on in the game's DynOS menu.", L"good"};
    }
    // zz_ sorts after base.zip, so the game gives it priority.
    fs::path dest = gameDir / L"res" / (L"zz_" + name + L".zip");
    if (fs::exists(dest, ec)) return {L"Already installed: " + name, L"bad"};
    fs::path stage = found.dir;
    if (!fs::is_directory(stage / L"gfx", ec)) {
        stage = work / L"stage";
        fs::create_directories(stage, ec);
        fs::copy(found.dir, stage / L"gfx", fs::copy_options::recursive, ec);
        if (ec) return {L"Copy failed: " + widen(ec.message()), L"bad"};
    }
    fs::create_directories(dest.parent_path(), ec);
    fs::path tmp = work / L"pack.zip";
    postLater(logJson(L"Packing (large texture packs take a few minutes)...\n"));
    if (run(systemExe(L"tar.exe") + L" -a -cf " + quoteArg(tmp.wstring()) + L" -C " + quoteArg(stage.wstring()) + L" gfx"))
        return {L"Could not create the texture zip.", L"bad"};
    fs::rename(tmp, dest, ec);
    if (ec) { ec.clear(); fs::copy_file(tmp, dest, ec); }
    if (ec) return {L"Copy failed: " + widen(ec.message()), L"bad"};
    return {L"Texture pack installed: " + name + L" (the build needs EXTERNAL_DATA=1).", L"good"};
}

// Replaces one game texture: the png is put at the same path as the original, in zz_custom.zip.
static JobResult replaceTexture(const fs::path& png, const fs::path& gameDir, const fs::path& stage, const fs::path& work) {
    std::error_code ec;
    fs::path base = gameDir / L"res" / L"base.zip", list = work / L"list.txt";
    if (!fs::exists(base, ec)) return {L"res\\base.zip not found: this needs a build made with EXTERNAL_DATA=1.", L"bad"};
    // tar writes the list to a file so it does not flood the log.
    wstring cmd = systemExe(L"cmd.exe") + L" /d /s /c \"" + systemExe(L"tar.exe") + L" -tf " + quoteArg(base.wstring()) +
                  L" > " + quoteArg(list.wstring()) + L"\"";
    if (run(cmd)) return {L"Could not read base.zip.", L"bad"};
    std::ifstream f(list);
    std::string line, want = narrow(png.filename().wstring());
    int count = 0;
    while (std::getline(f, line)) {
        while (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() < want.size() || line.compare(line.size() - want.size(), want.size(), want)) continue;
        if (line.size() > want.size() && line[line.size() - want.size() - 1] != '/') continue;
        if (line.find("..") != std::string::npos) continue;
        fs::path to = stage / widen(line);
        fs::create_directories(to.parent_path(), ec);
        fs::copy_file(png, to, fs::copy_options::overwrite_existing, ec);
        if (ec) return {L"Copy failed: " + widen(ec.message()), L"bad"};
        postLater(logJson(L"Replaces " + widen(line) + L"\n"));
        count++;
    }
    if (!count) return {L"No game texture is called " + png.filename().wstring() + L".", L"bad"};
    fs::path tmp = work / L"custom.zip", dest = gameDir / L"res" / L"zzz_custom.zip";
    if (run(systemExe(L"tar.exe") + L" -a -cf " + quoteArg(tmp.wstring()) + L" -C " + quoteArg(stage.wstring()) + L" gfx"))
        return {L"Could not create zzz_custom.zip.", L"bad"};
    fs::copy_file(tmp, dest, fs::copy_options::overwrite_existing, ec);
    if (ec) return {L"Copy failed (close the game): " + widen(ec.message()), L"bad"};
    fs::remove(dest.wstring() + L".off", ec);
    fs::remove(dest.wstring() + L".full", ec);  // rebuilt from your pictures: all are on again
    return {L"Texture replaced.", L"good"};
}

// src is a local file/folder, or url / catalog entry to download first.
static void addPack(fs::path src, wstring url, const Ini& entry) {
    fs::path exe = gameExe();
    if (!present(exe)) { bad(L"Install the build first."); return; }
    if (adopted() && !ask(L"This adds files to your existing build:\n" + exe.parent_path().wstring() + L"\nContinue?")) return;
    fs::path gameDir = exe.parent_path(), work = dataDir / L"tmp", stage = dataDir / L"custom" / current;
    Ini e = entry;
    bool sm64ex = !exeKind();
    startJob(L"Adding pack...", [=]() mutable -> JobResult {
        std::error_code ec;
        fs::remove_all(work, ec);
        fs::create_directories(work, ec);
        std::wstring curl = systemExe(L"curl.exe") + L" -fL --no-progress-meter --proto =https ";
        if (!e[L"repo"].empty()) {
            fs::path json = work / L"release.json";
            if (run(curl + L"-o " + quoteArg(json.wstring()) + L" " +
                    quoteArg(L"https://api.github.com/repos/" + e[L"repo"] + L"/releases/latest")))
                return {L"Could not reach GitHub.", L"bad"};
            std::ifstream f(json, std::ios::binary);
            url = releaseAsset(std::string(std::istreambuf_iterator<char>(f), {}), e[L"ext"]);
            if (url.empty()) return {L"No download found in the latest release.", L"bad"};
        }
        if (!url.empty()) {
            wstring file = url.substr(url.find_last_of(L'/') + 1);
            file = file.substr(0, file.find(L'?'));
            for (wchar_t& c : file) if (wcschr(L"\\:*\"<>|", c)) c = L'_';
            if (file.size() < 4 || file == L".." ) file = L"pack.zip";
            src = work / file;
            postLater(logJson(L"Downloading " + url + L"\n"));
            if (run(curl + L"-o " + quoteArg(src.wstring()) + L" " + quoteArg(url)))
                return {L"Download failed; see the log.", L"bad"};
        }
        JobResult r = _wcsicmp(src.extension().c_str(), L".png") ? installPack(src, gameDir, work, sm64ex)
                                                                 : replaceTexture(src, gameDir, stage, work);
        fs::remove_all(work, ec);
        return r;
    });
}

// ---------- sharing a preset ----------
// What travels: the game to build and its patches. Never folders, launch options or connection details.
static const wchar_t* SHARED_KEYS[] = {L"name", L"repo", L"branch", L"region", L"flags", L"patch_repo", L"patch_branch", L"ap"};
static bool isShippedPatch(const wstring& x) { return x.rfind(L"enhancements/", 0) == 0 && x.find(L"..") == wstring::npos; }

static void exportPreset() {
    Ini p = preset();
    if (current.empty() || exeKind()) { bad(L"Only presets built from source can be shared."); return; }
    wstring file = p[L"name"];
    for (wchar_t& c : file) if (wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    wstring to = saveAs(file + L".zip", L"Shared preset (*.zip)\0*.zip\0", L"zip");
    if (to.empty()) return;
    std::error_code ec;
    fs::path stage = dataDir / L"tmp";
    fs::remove_all(stage, ec);
    fs::create_directories(stage / L"patches", ec);
    Ini out = {{L"kind", L"source"}};
    for (const wchar_t* k : SHARED_KEYS) out[k] = p[k];
    wstring list;
    for (auto& x : split(p[L"patches"], L'|')) {
        wstring entry = x;
        if (!isShippedPatch(x)) {  // a file of yours: put a copy in the zip
            entry = fs::path(x).filename().wstring();
            fs::copy_file(x, stage / L"patches" / entry, fs::copy_options::overwrite_existing, ec);
            if (ec) { bad(L"Could not copy the patch " + x); return; }
        }
        list += (list.empty() ? L"" : L"|") + entry;
    }
    out[L"patches"] = list;
    bool ok = saveIni(stage / L"preset.ini", out) &&
              !run(systemExe(L"tar.exe") + L" -a -cf " + quoteArg(to) + L" -C " + quoteArg(stage.wstring()) + L" preset.ini patches");
    fs::remove_all(stage, ec);
    if (ok) good(L"Preset exported."); else bad(L"Could not write " + to);
}

static void importPreset() {
    wstring from = pickFile(L"Shared preset (*.zip)\0*.zip\0");
    if (from.empty()) return;
    std::error_code ec;
    fs::path stage = dataDir / L"tmp";
    fs::remove_all(stage, ec);
    fs::create_directories(stage, ec);
    if (run(systemExe(L"tar.exe") + L" -xf " + quoteArg(from) + L" -C " + quoteArg(stage.wstring()))) { bad(L"Could not open the file."); return; }
    Ini in = loadIni(stage / L"preset.ini"), p = {{L"kind", L"source"}};
    for (const wchar_t* k : SHARED_KEYS) p[k] = in[k];
    // The file comes from someone else: it ends up on a command line.
    bool flagsOk = std::all_of(p[L"flags"].begin(), p[L"flags"].end(), [](wchar_t c) { return iswalnum(c) || wcschr(L"_=. -", c); });
    if (p[L"repo"].rfind(L"https://", 0) != 0 || p[L"branch"].empty() || !flagsOk) { bad(L"This is not a valid shared preset."); return; }
    auto entries = split(in[L"patches"], L'|');
    wstring names;
    for (auto& x : entries) names += L"\n" + x;
    if (!ask(L"Import \"" + p[L"name"] + L"\"?\nGame: " + p[L"repo"] + L" (" + p[L"branch"] + L")\nPatches:" + names +
             L"\n\nBuilding it runs this code on your PC. Only import from people you trust."))
        return;
    fs::path f = newPresetPath(L"shared"), dest = dataDir / L"shared" / f.stem();
    fs::create_directories(dest, ec);
    wstring list;
    for (auto& x : entries) {
        wstring entry = x;
        if (!isShippedPatch(x)) {
            fs::path name = fs::path(x).filename();
            fs::copy_file(stage / L"patches" / name, dest / name, fs::copy_options::overwrite_existing, ec);
            if (ec) { bad(L"A patch is missing from the file: " + name.wstring()); return; }
            entry = (dest / name).wstring();
        }
        list += (list.empty() ? L"" : L"|") + entry;
    }
    p[L"patches"] = list;
    fs::remove_all(stage, ec);
    if (!saveIni(f, p)) { bad(L"Could not write the preset file."); return; }
    form.clear();
    select(f.stem().wstring());
    good(L"Preset imported.");
}

// ---------- textures inside a pack ----------
// The untouched pack is kept beside it as <name>.zip.full once a texture is unticked.
static fs::path fullPack(const fs::path& pack) {
    fs::path p = pack;
    if (p.extension() == L".off") p.replace_extension();
    return p.wstring() + L".full";
}

static std::vector<std::string> zipEntries(const fs::path& zip) {
    std::string out;
    std::vector<std::string> names;
    if (run(systemExe(L"tar.exe") + L" -tf " + quoteArg(zip.wstring()), &out)) return names;
    std::istringstream in(out);
    for (std::string line; std::getline(in, line);) {
        while (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line.back() != '/') names.push_back(line);
    }
    return names;
}

static void listTextures(const fs::path& pack) {
    startJob(L"Reading the pack...", [pack]() -> JobResult {
        std::error_code ec;
        fs::path full = fullPack(pack);
        bool edited = fs::exists(full, ec);
        auto now = zipEntries(pack), all = edited ? zipEntries(full) : now;
        if (all.empty()) return {L"Could not read the pack.", L"bad"};
        std::set<std::string> used(now.begin(), now.end());
        wstring items, off;
        for (auto& n : all) {
            items += (items.empty() ? L"" : L",") + jsonStr(widen(n));
            if (!used.count(n)) off += (off.empty() ? L"" : L",") + jsonStr(widen(n));
        }
        postLater(L"{\"type\":\"textures\",\"pack\":" + jsonStr(pack.wstring()) + L",\"items\":[" + items + L"],\"off\":[" + off + L"]}");
        return {L"Untick the textures you do not want, then click Apply.", L""};
    });
}

static void applyTextures(const fs::path& pack, const std::vector<wstring>& off) {
    fs::path work = dataDir / L"tmp";
    startJob(L"Rewriting the pack (a large one takes a few minutes)...", [pack, off, work]() -> JobResult {
        std::error_code ec;
        fs::path full = fullPack(pack);
        bool edited = fs::exists(full, ec);
        if (off.empty()) {  // everything ticked: put the original back
            if (edited) {
                fs::remove(pack, ec);
                fs::rename(full, pack, ec);
                if (ec) return {L"Failed (close the game): " + widen(ec.message()), L"bad"};
            }
            return {L"All textures are used.", L"good"};
        }
        fs::remove_all(work, ec);
        fs::create_directories(work, ec);
        {
            std::ofstream list(work / L"exclude.txt", std::ios::binary);
            for (auto& x : off) {
                for (char c : narrow(x)) {
                    if (strchr("*?[]\\", c)) list << '\\';  // tar reads these as wildcards
                    list << c;
                }
                list << '\n';
            }
        }
        fs::path out = work / L"pack.zip";
        if (run(systemExe(L"tar.exe") + L" --format=zip -cf " + quoteArg(out.wstring()) + L" -X " +
                quoteArg((work / L"exclude.txt").wstring()) + L" " + quoteArg(L"@" + (edited ? full : pack).wstring())))
            return {L"Could not rewrite the pack.", L"bad"};
        if (!edited) fs::rename(pack, full, ec);
        if (!ec) fs::copy_file(out, pack, fs::copy_options::overwrite_existing, ec);
        if (ec) return {L"Failed (close the game): " + widen(ec.message()), L"bad"};
        fs::remove_all(work, ec);
        return {std::to_wstring(off.size()) + L" textures turned off.", L"good"};
    });
}

// ---------- play ----------
static int raiseGame = 0;  // timer ticks left to bring the game to the front

// The game opens behind the launcher: bring its window (not its console) to the front, once.
static BOOL CALLBACK raiseGameWindow(HWND w, LPARAM pid) {
    DWORD owner = 0;
    GetWindowThreadProcessId(w, &owner);
    if (owner != (DWORD)pid || !IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
    wchar_t cls[64] = {};
    GetClassNameW(w, cls, 64);
    if (wcscmp(cls, L"ConsoleWindowClass") == 0) return TRUE;
    // Windows may refuse the focus change: topmost and back still puts the window above the others.
    if (IsIconic(w)) ShowWindow(w, SW_RESTORE);
    SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_ASYNCWINDOWPOS);
    SetWindowPos(w, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_ASYNCWINDOWPOS);
    SetForegroundWindow(w);
    raiseGame--;  // a few ticks: the game can still be setting up its window
    return FALSE;
}

static void play() {
    if (current.empty()) return;
    if (game && WaitForSingleObject(game, 0) == WAIT_TIMEOUT) { bad(L"The game is already running."); return; }
    fs::path exe = gameExe();
    if (!present(exe)) {
        bad(exeKind() ? L"Game .exe not found. Choose it on the Build tab."
                      : L"This build is not compiled yet. Use Install / Rebuild on the Build tab.");
        return;
    }
    wstring cmd = quoteArg(exe.wstring());
    Ini p = preset();
    if (p[L"ap"] == L"1") {
        wstring err = apArgs({form[L"server"], form[L"slot"], form[L"password"], form[L"file"]}, cmd);
        if (!err.empty()) { bad(err); return; }
    }
    if (!p[L"args"].empty()) cmd += L" " + p[L"args"];

    // MinGW runtime DLLs live in MSYS2; make them visible to the game.
    wstring path(GetEnvironmentVariableW(L"PATH", nullptr, 0), 0);
    path.resize(GetEnvironmentVariableW(L"PATH", path.data(), (DWORD)path.size()));
    SetEnvironmentVariableW(L"PATH", ((fs::path(settings()[L"msys"]) / L"mingw64" / L"bin").wstring() + L";" + path).c_str());
    STARTUPINFOW si = {sizeof si};
    si.dwFlags = STARTF_USESHOWWINDOW;  // keep the game's console out of the way
    si.wShowWindow = SW_SHOWMINNOACTIVE;
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE,
                             nullptr, exe.parent_path().c_str(), &si, &pi);
    DWORD error = GetLastError();
    SetEnvironmentVariableW(L"PATH", path.c_str());
    if (!ok) { bad(L"Windows could not start the game (error " + std::to_wstring(error) + L")."); return; }
    CloseHandle(pi.hThread);
    if (game) CloseHandle(game);
    game = pi.hProcess;
    raiseGame = 6;
    AllowSetForegroundWindow(pi.dwProcessId);
    SetTimer(hwnd, 1, 500, nullptr);
    good(L"Game started.");
}

// ---------- actions from the page ----------
static void action(const wstring& message) {
    auto lines = split(message, L'\n');
    if (lines.empty()) return;
    wstring a = lines[0];
    Ini in;
    for (size_t i = 1; i < lines.size(); i++) {
        size_t eq = lines[i].find(L'=');
        if (eq != wstring::npos) in[lines[i].substr(0, eq)] = trim(lines[i].substr(eq + 1));
    }
    // split() drops empty lines only, so empty values still arrive as "key=".
    wstring id = in[L"id"], field = in[L"field"], pack = in[L"pack"], url = in[L"url"];
    if (in.count(L"name")) form = in;
    std::error_code ec;

    if (a == L"ready") { select(settings()[L"last"].empty() || !present(presetFile(settings()[L"last"])) ? L"" : settings()[L"last"]);
                         if (current.empty()) selectFirst(); return; }
    if (a == L"cancel") {
        if (busy && ask(L"Cancel the running job?") && busy) { cancelled = true; TerminateJobObject(jobObject, 1223); }
        return;
    }
    if (a == L"open") {
        fs::path d = exeKind() ? gameExe().parent_path() : buildDir();
        if (fs::is_directory(d, ec)) ShellExecuteW(hwnd, L"open", d.c_str(), nullptr, nullptr, SW_SHOW);
        else bad(L"Folder does not exist yet.");
        return;
    }
    if (a == L"play") { saveForm(); play(); return; }
    if (busy) return;
    saveForm();

    if (a == L"select") { form.clear(); if (present(presetFile(id))) select(id); }
    else if (a == L"refresh") sendState();
    else if (a == L"source" && !current.empty()) {  // fill the preset from one of the known repositories
        Ini t = loadIni(dataDir / L"templates" / (id + L".ini")), p = preset();
        if (t[L"repo"].empty()) return;
        for (const wchar_t* k : {L"repo", L"branch", L"flags", L"patch_repo", L"patch_branch"}) p[k] = t[k];
        // Patches downloaded for the previous version do not fit this one.
        wstring downloads = (dataDir / L"patches").wstring() + L"\\";
        for (const wchar_t* k : {L"patches", L"optional", L"order"}) {
            wstring kept;
            for (auto& x : split(p[k], L'|'))
                if (x.rfind(downloads, 0) != 0 && x.rfind((dataDir / L"bundled").wstring(), 0) != 0) kept += (kept.empty() ? L"" : L"|") + x;
            p[k] = kept;
        }
        if (!saveIni(presetFile(current), p)) bad(L"Could not write the preset file.");
        sendState();
    }
    else if (a == L"loadprofile") {
        Ini p = loadIni(profileFile(form[L"profile"]));
        if (!p.empty()) {
            form[L"server"] = p[L"server"];
            form[L"slot"] = p[L"slot"];
            form[L"password"] = protect(p[L"password"], false);
            form[L"file"] = p[L"file"];
        }
        sendState();
    } else if (a == L"saveprofile") {
        wstring name = form[L"profile"].empty() ? form[L"slot"] : form[L"profile"];
        if (name.empty()) { bad(L"Type a profile name first."); return; }
        Ini p = {{L"server", form[L"server"]}, {L"slot", form[L"slot"]},
                 {L"password", protect(form[L"password"], true)}, {L"file", form[L"file"]}};
        if (!saveIni(profileFile(name), p)) { bad(L"Could not save the profile."); return; }
        form[L"profile"] = profileFile(name).stem().wstring();
        saveForm();
        sendState();
        good(L"Profile saved.");
    } else if (a == L"deleteprofile") {
        fs::path f = profileFile(form[L"profile"]);
        if (!form[L"profile"].empty() && present(f) && ask(L"Delete profile \"" + form[L"profile"] + L"\"?")) {
            fs::remove(f, ec);
            form[L"profile"] = L"";
            saveForm();
            sendState();
        }
    } else if (a == L"browse") {
        wstring v;
        if (field == L"dir" || field == L"msys") v = pickFolder(field == L"dir" ? L"Build folder (no spaces)" : L"MSYS2 folder (usually C:\\msys64)");
        else if (field == L"exe") v = pickFile(L"Programs (*.exe)\0*.exe\0");
        else if (field == L"file") v = pickFile(L"Archipelago SM64 (*.apsm64ex)\0*.apsm64ex\0All files\0*.*\0");
        else if (field == L"us" || field == L"jp") {
            v = pickFile(L"N64 ROM (*.z64)\0*.z64\0All files\0*.*\0");
            if (!v.empty()) {
                wstring err = checkRom(v, field);
                if (err.empty()) good(L"ROM verified."); else bad(err);
            }
        }
        if (!v.empty()) post(L"{\"type\":\"set\"," + q(L"field", field) + L"," + q(L"value", v) + L"}");
    } else if (a == L"new") {
        // Added from a template, or blank.
        Ini p = id.empty() ? Ini() : loadIni(dataDir / L"templates" / (id + L".ini"));
        if (!id.empty() && p.empty()) return;
        if (id.empty()) {  // "Blank": start from the official Archipelago values, under its own name
            p = loadIni(dataDir / L"templates" / L"1_archipelago.ini");
            p[L"name"] = L"New preset";
            p.emplace(L"kind", L"source");
            p.emplace(L"region", L"us");
        }
        fs::path f = newPresetPath(id.empty() ? L"custom" : id);
        if (!saveIni(f, p)) { bad(L"Could not write the preset file."); return; }
        form.clear();
        select(f.stem().wstring());
        post(L"{\"type\":\"tab\",\"tab\":\"build\"}");
    } else if (a == L"duplicate" && !current.empty()) {
        Ini p = preset();
        fs::path f = newPresetPath(current + L"_copy");
        p[L"name"] += L" (copy)";
        p[L"adopted"] = L"0";
        p[L"dir"] = L"";  // a copy never shares the original's folder
        saveIni(f, p);
        form.clear();
        select(f.stem().wstring());
    } else if (a == L"remove" && !current.empty()) {
        removePreset();
    } else if (a == L"adopt") {
        wstring v = pickFolder(L"Select an already compiled source folder (it contains build\\us_pc)");
        if (v.empty()) return;
        wstring made = adoptBuild(v);
        if (made.empty()) bad(L"No build\\us_pc\\sm64*.exe in that folder. For a prebuilt game use \"Custom / prebuilt\".");
        else { form.clear(); select(made); }
    } else if (a == L"addpatch") {
        wstring v = pickFile(L"Patches (*.patch;*.diff)\0*.patch;*.diff\0");
        if (v.empty()) return;
        extraPatches.insert(v);
        Ini p = preset();
        p[L"patches"] += (p[L"patches"].empty() ? L"" : L"|") + v;
        saveIni(presetFile(current), p);
        sendState();
    }
    else if (a == L"image" && !current.empty()) {
        wstring v = pickFile(L"Pictures (*.png;*.jpg)\0*.png;*.jpg;*.jpeg\0");
        if (v.empty()) return;
        if (fs::file_size(v, ec) > 2 * 1024 * 1024 || ec) { bad(L"Choose a picture under 2 MB."); return; }
        fs::path dir = dataDir / L"images";
        fs::create_directories(dir, ec);
        bool png = !_wcsicmp(fs::path(v).extension().c_str(), L".png");
        fs::remove(dir / (current + (png ? L".jpg" : L".png")), ec);
        fs::copy_file(v, dir / (current + (png ? L".png" : L".jpg")), fs::copy_options::overwrite_existing, ec);
        if (ec) bad(L"Could not copy the picture.");
        sendState();
    }
    else if (a == L"faststart") {
        // The game rewrites its config when it closes.
        if (game && WaitForSingleObject(game, 0) == WAIT_TIMEOUT) bad(L"Close the game first.");
        else if (!setFastStart(in[L"on"] == L"1")) bad(L"Could not write " + gameConfig().wstring());
        sendState();
    }
    else if (a == L"export") exportPreset();
    else if (a == L"import") importPreset();
    else if (a == L"getpatches") getPatches();
    else if (a == L"checkpatches") checkPatches();
    else if (a == L"build") build();
    else if (a == L"update") checkUpdate();
    else if (a == L"clean") cleanOld();
    else if (a == L"check") requirements(false);
    else if (a == L"install") requirements(true);
    else if (a == L"packfile") {
        wstring v = pickFile(L"Packs and textures (*.zip;*.7z;*.png)\0*.zip;*.7z;*.png\0");
        if (!v.empty()) addPack(v, L"", {});
    } else if (a == L"packfolder") {
        wstring v = pickFolder(L"Select a texture pack or DynOS pack folder");
        if (!v.empty()) addPack(v, L"", {});
    } else if (a == L"packurl") {
        if (url.rfind(L"https://", 0) != 0) { bad(L"Enter an https:// link to a .zip or .7z file."); return; }
        if (ask(L"Download and add:\n" + url)) addPack(L"", url, {});
    } else if (a == L"packcatalog") {
        Ini e = loadIni(dataDir / L"catalog" / (id + L".ini"));
        if (!e[L"file"].empty()) addPack(dataDir / L"extras" / e[L"file"], L"", {});  // shipped with the launcher
        else if (!e[L"repo"].empty() && ask(L"Download \"" + e[L"name"] + L"\" from github.com/" + e[L"repo"] + L"?"))
            addPack(L"", L"", e);
    } else if (a == L"packtoggle" || a == L"packremove" || a == L"texlist" || a == L"texapply") {
        fs::path target(pack);
        // Only items this preset's game folder actually lists.
        bool listed = false;
        for (auto& item : packItems()) listed |= item.find(q(L"path", pack)) != wstring::npos;
        if (!listed) return;
        if (a == L"texlist") { listTextures(target); return; }
        if (a == L"texapply") { applyTextures(target, split(in[L"off"], L'|')); return; }
        if (a == L"packtoggle") {
            fs::path other = target.extension() == L".off" ? target.parent_path() / target.stem() : fs::path(pack + L".off");
            wstring folder = target.parent_path().filename().wstring();
            if (fs::is_directory(target, ec) && (folder == L"packs" || folder == L"off")) {  // DynOS
                other = target.parent_path().parent_path() / (folder == L"packs" ? L"off" : L"packs") / target.filename();
                fs::create_directories(other.parent_path(), ec);
            }
            fs::rename(target, other, ec);
        } else if (ask(L"Permanently delete this pack from the build?\n" + pack)) {
            fs::remove_all(target, ec);
            std::error_code ignored;
            fs::remove(fullPack(target), ignored);
            if (target.filename().wstring().rfind(L"zzz_custom.zip", 0) == 0) fs::remove_all(dataDir / L"custom" / current, ignored);
        }
        if (ec) bad(L"Failed (close the game): " + widen(ec.message()));
        sendState();
    }
}

// ---------- window ----------
static void firstRun() {
    Ini s = settings();
    std::error_code ec;
    if (s[L"msys"].empty()) s[L"msys"] = L"C:\\msys64";
    for (const wchar_t* r : {L"us", L"jp"}) {
        wstring key = wstring(L"rom_") + r;
        fs::path rom = appDir / (wstring(L"baserom.") + r + L".z64");
        if (s[key].empty() && fs::exists(rom, ec)) s[key] = rom.wstring();
    }
    // Builds already sitting next to the launcher are registered once, read-only.
    if (s[L"scanned"].empty()) {
        for (auto& e : fs::directory_iterator(appDir, ec)) {
            if (!e.is_directory(ec) || e.path().filename() == L"builds") continue;
            wstring id = adoptBuild(e.path());
            if (!id.empty() && s[L"last"].empty()) s[L"last"] = id;
        }
        s[L"scanned"] = L"1";
    }
    saveIni(settingsFile(), s);
}

static void resize() {
    RECT r;
    GetClientRect(hwnd, &r);
    if (controller) controller->put_Bounds(r);
}

static void webViewError() {
    MessageBoxW(hwnd, L"The Microsoft Edge WebView2 Runtime is required.\n"
                      L"Get it from https://developer.microsoft.com/microsoft-edge/webview2/",
                L"SM64 Launcher", MB_ICONERROR);
    DestroyWindow(hwnd);
}

static void startWebView() {
    wstring data = (dataDir / L"webview").wstring();
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, data.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(result) || !env) { webViewError(); return S_OK; }
                env->CreateCoreWebView2Controller(hwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [](HRESULT result, ICoreWebView2Controller* c) -> HRESULT {
                            if (FAILED(result) || !c) { webViewError(); return S_OK; }
                            controller = c;
                            c->get_CoreWebView2(&web);
                            ComPtr<ICoreWebView2Settings> set;
                            web->get_Settings(&set);
                            set->put_AreDevToolsEnabled(FALSE);
                            set->put_AreDefaultContextMenusEnabled(FALSE);
                            set->put_IsStatusBarEnabled(FALSE);
                            ComPtr<ICoreWebView2Settings4> set4;  // no Edge suggestions under the fields
                            if (SUCCEEDED(set.As(&set4))) {
                                set4->put_IsGeneralAutofillEnabled(FALSE);
                                set4->put_IsPasswordAutosaveEnabled(FALSE);
                            }
                            EventRegistrationToken token;
                            web->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        LPWSTR s = nullptr;
                                        // Handled later: dialogs must not open inside a WebView2 callback.
                                        if (SUCCEEDED(args->TryGetWebMessageAsString(&s)) && s) {
                                            PostMessageW(hwnd, WM_UIMSG, 0, (LPARAM) new wstring(s));
                                            CoTaskMemFree(s);
                                        }
                                        return S_OK;
                                    }).Get(), &token);
                            resize();
                            HRSRC res = FindResourceW(nullptr, L"UI", RT_RCDATA);
                            HGLOBAL mem = res ? LoadResource(nullptr, res) : nullptr;
                            if (!mem) return E_FAIL;
                            std::string html((const char*)LockResource(mem), SizeofResource(nullptr, res));
                            web->NavigateToString(widen(html).c_str());
                            return S_OK;
                        }).Get());
                return S_OK;
            }).Get());
    if (FAILED(hr)) webViewError();
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_SIZE: resize(); return 0;
    case WM_GETMINMAXINFO: ((MINMAXINFO*)l)->ptMinTrackSize = {900, 600}; return 0;
    case WM_UIMSG: { std::unique_ptr<wstring> s((wstring*)l); action(*s); return 0; }
    case WM_POST: { std::unique_ptr<wstring> s((wstring*)l); post(*s); return 0; }
    case WM_JOBDONE: {
        std::unique_ptr<JobResult> r((JobResult*)l);
        busy = false;
        CloseHandle(jobObject);
        jobObject = nullptr;
        sendState();
        status(r->text, r->level);
        return 0;
    }
    case WM_TIMER: {
        DWORD code;
        if (game && raiseGame > 0) EnumWindows(raiseGameWindow, (LPARAM)GetProcessId(game));
        if (game && GetExitCodeProcess(game, &code) && code != STILL_ACTIVE) {
            KillTimer(h, 1);
            CloseHandle(game);
            game = nullptr;
            if (code == 0) status(L"Game closed.");
            else bad(L"Game exited with an error (code " + std::to_wstring(code) + L"). Check server, slot and build.");
        }
        return 0;
    }
    case WM_CLOSE:
        if (busy && !ask(L"A job is running. Close and stop it?")) return 0;
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    wchar_t self[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, self, MAX_PATH * 4);
    appDir = fs::path(self).parent_path();
    dataDir = appDir / L"launcher";

    WNDCLASSW wc = {};
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(15, 15, 16));
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"SM64Launcher";
    RegisterClassW(&wc);
    UINT dpi = GetDpiForSystem();
    RECT r = {0, 0, MulDiv(1040, dpi, 96), MulDiv(720, dpi, 96)};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    hwnd = CreateWindowW(wc.lpszClassName, L"SM64 Launcher", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                         r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    // The user's own window and taskbar icon, if they put one there.
    for (int big : {0, 1}) {
        int size = GetSystemMetrics(big ? SM_CXICON : SM_CXSMICON);
        if (HANDLE icon = LoadImageW(nullptr, (dataDir / L"icon.ico").c_str(), IMAGE_ICON, size, size, LR_LOADFROMFILE))
            SendMessageW(hwnd, WM_SETICON, big ? ICON_BIG : ICON_SMALL, (LPARAM)icon);
    }
    BOOL dark = TRUE;  // title bar
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    firstRun();
    ShowWindow(hwnd, show);
    startWebView();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}
