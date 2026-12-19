// EasyPlayer v1.0.0
// Native launcher: local HTTP server + real Google Chrome in --app mode
// with a dedicated profile, so Chrome Live Caption + Live Translate
// shows auto-translated captions inside the player window.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wincrypt.h>
#include <shlobj.h>
#include <shellapi.h>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include "player_html.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

static std::vector<std::wstring> g_files;      // media files from command line
static std::string g_token;
static std::atomic<long long> g_lastBeat{0};   // GetTickCount64 of last heartbeat
static std::atomic<long long> g_byeAt{0};      // tick when page said bye (0 = none)
static bool g_selfTest = false;
static std::wstring g_selfTestInfoPath;
static std::wstring g_chromePath;    // resolved before server starts
static std::wstring g_profileDir;    // dedicated Chrome profile
static std::atomic<long long> g_lastSettingsOpen{0};

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static std::wstring LowerW(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}
static std::wstring ExtOf(const std::wstring& path) {
    size_t p = path.find_last_of(L'.');
    size_t s = path.find_last_of(L"\\/");
    if (p == std::wstring::npos || (s != std::wstring::npos && p < s)) return L"";
    return LowerW(path.substr(p));
}
static std::wstring BaseName(const std::wstring& path) {
    size_t s = path.find_last_of(L"\\/");
    return (s == std::wstring::npos) ? path : path.substr(s + 1);
}
static bool FileExistsW(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static std::wstring MimeOf(const std::wstring& path) {
    std::wstring e = ExtOf(path);
    if (e == L".mp4" || e == L".m4v") return L"video/mp4";
    if (e == L".mkv") return L"video/x-matroska";
    if (e == L".webm") return L"video/webm";
    if (e == L".mov") return L"video/quicktime";
    if (e == L".mp3") return L"audio/mpeg";
    if (e == L".wav") return L"audio/wav";
    if (e == L".ogg" || e == L".oga") return L"audio/ogg";
    if (e == L".ogv") return L"video/ogg";
    if (e == L".flac") return L"audio/flac";
    if (e == L".m4a" || e == L".aac") return L"audio/mp4";
    if (e == L".opus") return L"audio/opus";
    return L"application/octet-stream";
}
static bool IsMediaExt(const std::wstring& path) {
    static const wchar_t* exts[] = {L".mp4",L".mkv",L".webm",L".mov",L".m4v",L".avi",
        L".wmv",L".mp3",L".wav",L".ogg",L".ogv",L".flac",L".m4a",L".aac",L".opus",L".ts",L".m2ts"};
    std::wstring e = ExtOf(path);
    for (auto x : exts) if (e == x) return true;
    return false;
}

// ---------- Chrome discovery ----------
static std::wstring FindChrome() {
    const wchar_t* sub = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\chrome.exe";
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        wchar_t buf[MAX_PATH * 2] = {};
        DWORD sz = sizeof(buf), type = 0;
        if (RegGetValueW(root, sub, nullptr, RRF_RT_REG_SZ, &type, buf, &sz) == ERROR_SUCCESS) {
            std::wstring p = buf;
            if (!p.empty() && p.front() == L'"') p = p.substr(1, p.find(L'"', 1) - 1);
            if (FileExistsW(p)) return p;
        }
    }
    wchar_t pf[MAX_PATH] = {}, pf86[MAX_PATH] = {}, local[MAX_PATH] = {};
    GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
    GetEnvironmentVariableW(L"ProgramFiles(x86)", pf86, MAX_PATH);
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    std::vector<std::wstring> cand = {
        std::wstring(pf) + L"\\Google\\Chrome\\Application\\chrome.exe",
        std::wstring(pf86) + L"\\Google\\Chrome\\Application\\chrome.exe",
        std::wstring(local) + L"\\Google\\Chrome\\Application\\chrome.exe",
    };
    for (auto& c : cand) if (FileExistsW(c)) return c;
    return L"";
}

// ---------- Dedicated Chrome profile seeding ----------
// Pref keys verified in Chromium components/live_caption/pref_names.h:
//   accessibility.captions.live_caption_enabled        (bool)
//   accessibility.captions.live_translate_enabled      (bool)
//   accessibility.captions.live_translate_target_language (string, e.g. "ko")
//   accessibility.captions.live_caption_language       (string, source language)
static std::wstring ProfileDir() {
    wchar_t local[MAX_PATH] = {};
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    return std::wstring(local) + L"\\EasyPlayer\\ChromeProfile";
}
static void SeedProfileIfNew(const std::wstring& profileDir) {
    std::wstring defDir = profileDir + L"\\Default";
    std::wstring prefPath = defDir + L"\\Preferences";
    if (FileExistsW(prefPath)) return;  // existing profile: never overwrite
    SHCreateDirectoryExW(nullptr, defDir.c_str(), nullptr);
    const char* json =
        "{\n"
        "  \"accessibility\": {\"captions\": {\n"
        "    \"live_caption_enabled\": true,\n"
        "    \"live_translate_enabled\": true,\n"
        "    \"live_translate_target_language\": \"ko\"\n"
        "  }},\n"
        "  \"intl\": {\"accept_languages\": \"ko-KR,ko,en-US,en\"},\n"
        "  \"profile\": {\"exit_type\": \"Normal\", \"exited_cleanly\": true},\n"
        "  \"session\": {\"restore_on_startup\": 5}\n"
        "}\n";
    HANDLE h = CreateFileW(prefPath.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, json, (DWORD)strlen(json), &written, nullptr);
        CloseHandle(h);
    }
}

// ---------- Caption settings window ----------
// The player runs in Chrome --app mode (no address bar) with a dedicated
// profile, so the user has no way to reach chrome://settings/accessibility
// for that profile on their own. This opens a normal Chrome window with the
// SAME dedicated profile at that one fixed settings page. The URL is
// hard-coded here on purpose: the HTTP endpoint must never accept a URL or
// command from the request.
static bool OpenCaptionSettings() {
    long long now = (long long)GetTickCount64();
    long long last = g_lastSettingsOpen.load();
    if (last != 0 && now - last < 2000) return true;  // double-click guard
    std::wstring chrome = g_chromePath.empty() ? FindChrome() : g_chromePath;
    if (chrome.empty()) return false;
    std::wstring profile = g_profileDir.empty() ? ProfileDir() : g_profileDir;
    SeedProfileIfNew(profile);
    std::wstring cmd = L"\"" + chrome + L"\" --user-data-dir=\"" + profile +
        L"\" --no-first-run --no-default-browser-check"
        L" --new-window chrome://settings/accessibility";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                        0, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    g_lastSettingsOpen = now;
    return true;
}

// ---------- OpenWith registration (HKCU, no default-app hijack) ----------
static void RegisterOpenWith() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" \"%1\"";
    auto setVal = [](const std::wstring& key, const wchar_t* name, const std::wstring& val) {
        HKEY h = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0,
                            KEY_SET_VALUE, nullptr, &h, nullptr) == ERROR_SUCCESS) {
            RegSetValueExW(h, name, 0, REG_SZ, (const BYTE*)val.c_str(),
                           (DWORD)((val.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(h);
        }
    };
    setVal(L"Software\\Classes\\EasyPlayer.Video", nullptr, L"EasyPlayer 동영상");
    setVal(L"Software\\Classes\\EasyPlayer.Video\\DefaultIcon", nullptr,
           std::wstring(exe) + L",0");
    setVal(L"Software\\Classes\\EasyPlayer.Video\\shell\\open\\command", nullptr, cmd);
    setVal(L"Software\\Classes\\Applications\\EasyPlayer.exe\\shell\\open\\command", nullptr, cmd);
    setVal(L"Software\\Classes\\Applications\\EasyPlayer.exe", L"FriendlyAppName", L"EasyPlayer");
    static const wchar_t* exts[] = {L".mp4",L".mkv",L".webm",L".mov",L".m4v",
                                    L".mp3",L".wav",L".ogg",L".flac",L".m4a"};
    for (auto e : exts) {
        setVal(std::wstring(L"Software\\Classes\\") + e + L"\\OpenWithProgids",
               L"EasyPlayer.Video", L"");
    }
}

// ---------- HTTP server ----------
static bool SendAll(SOCKET s, const char* data, size_t len) {
    while (len > 0) {
        int chunk = (int)std::min<size_t>(len, 65536);
        int n = send(s, data, chunk, 0);
        if (n <= 0) return false;
        data += n; len -= (size_t)n;
    }
    return true;
}
static void SendText(SOCKET s, int code, const char* status,
                     const std::string& body, const char* ctype) {
    char hdr[512];
    snprintf(hdr, sizeof(hdr),
             "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
             "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
             code, status, ctype, body.size());
    SendAll(s, hdr, strlen(hdr));
    if (!body.empty()) SendAll(s, body.data(), body.size());
}
static std::string JsonEscape(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if ((unsigned char)c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
                else o += c;
        }
    }
    return o;
}
static std::string PlaylistJson() {
    std::string o = "[";
    for (size_t i = 0; i < g_files.size(); i++) {
        if (i) o += ",";
        o += "{\"name\":\"" + JsonEscape(WideToUtf8(BaseName(g_files[i]))) +
             "\",\"src\":\"media/" + std::to_string(i) + "\"}";
    }
    o += "]";
    return o;
}
static void ServeMedia(SOCKET s, size_t idx, const std::string& rangeHdr, bool headOnly) {
    if (idx >= g_files.size()) { SendText(s, 404, "Not Found", "not found", "text/plain"); return; }
    HANDLE h = CreateFileW(g_files[idx].c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { SendText(s, 404, "Not Found", "not found", "text/plain"); return; }
    LARGE_INTEGER sz{}; GetFileSizeEx(h, &sz);
    long long total = sz.QuadPart;
    long long start = 0, end = total - 1;
    bool partial = false;
    if (!rangeHdr.empty()) {
        // bytes=start-end / bytes=start- / bytes=-suffix
        long long a = -1, b = -1;
        const char* p = rangeHdr.c_str();
        if (strncmp(p, "bytes=", 6) == 0) {
            p += 6;
            char* e1 = nullptr;
            if (*p == '-') {
                long long suf = strtoll(p + 1, nullptr, 10);
                if (suf > 0) { start = std::max<long long>(0, total - suf); partial = true; }
            } else {
                a = strtoll(p, &e1, 10);
                if (e1 && *e1 == '-') {
                    if (*(e1 + 1)) b = strtoll(e1 + 1, nullptr, 10);
                    start = a; end = (b >= 0) ? std::min(b, total - 1) : total - 1;
                    partial = true;
                }
            }
        }
    }
    if (total == 0) { start = 0; end = -1; partial = false; }
    if (partial && (start > end || start >= total)) {
        char hdr[256];
        snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%lld\r\n"
                 "Content-Length: 0\r\nConnection: close\r\n\r\n", total);
        SendAll(s, hdr, strlen(hdr));
        CloseHandle(h);
        return;
    }
    long long len = (total == 0) ? 0 : (end - start + 1);
    std::string mime = WideToUtf8(MimeOf(g_files[idx]));
    char hdr[1024];
    if (partial) {
        snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 206 Partial Content\r\nContent-Type: %s\r\n"
                 "Content-Length: %lld\r\nContent-Range: bytes %lld-%lld/%lld\r\n"
                 "Accept-Ranges: bytes\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                 mime.c_str(), len, start, end, total);
    } else {
        snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\n"
                 "Accept-Ranges: bytes\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                 mime.c_str(), len);
    }
    SendAll(s, hdr, strlen(hdr));
    if (!headOnly && len > 0) {
        LARGE_INTEGER pos{}; pos.QuadPart = start;
        SetFilePointerEx(h, pos, nullptr, FILE_BEGIN);
        std::vector<char> buf(256 * 1024);
        long long remain = len;
        while (remain > 0) {
            DWORD want = (DWORD)std::min<long long>(remain, (long long)buf.size());
            DWORD got = 0;
            if (!ReadFile(h, buf.data(), want, &got, nullptr) || got == 0) break;
            if (!SendAll(s, buf.data(), got)) break;
            remain -= got;
        }
    }
    CloseHandle(h);
}
static std::string HeaderValue(const std::string& req, const char* name) {
    std::string low = req;
    for (auto& c : low) c = (char)tolower((unsigned char)c);
    std::string key = name;
    for (auto& c : key) c = (char)tolower((unsigned char)c);
    size_t p = low.find("\r\n" + key + ":");
    if (p == std::string::npos) return "";
    p += key.size() + 3;
    size_t e = req.find("\r\n", p);
    std::string v = req.substr(p, e - p);
    size_t a = v.find_first_not_of(" \t");
    size_t b = v.find_last_not_of(" \t\r");
    return (a == std::string::npos) ? "" : v.substr(a, b - a + 1);
}
static void HandleClient(SOCKET s) {
    std::string req;
    char buf[8192];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 65536) {
        int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) { closesocket(s); return; }
        req.append(buf, (size_t)n);
    }
    // request line
    std::string method, path;
    {
        size_t sp1 = req.find(' ');
        size_t sp2 = req.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos) { closesocket(s); return; }
        method = req.substr(0, sp1);
        path = req.substr(sp1 + 1, sp2 - sp1 - 1);
    }
    size_t q = path.find('?');
    if (q != std::string::npos) path = path.substr(0, q);
    std::string prefix = "/" + g_token;
    if (path.rfind(prefix, 0) != 0) {
        SendText(s, 403, "Forbidden", "forbidden", "text/plain");
        closesocket(s); return;
    }
    std::string sub = path.substr(prefix.size());
    if (sub.empty()) sub = "/";
    bool headOnly = (method == "HEAD");
    if (sub == "/" || sub == "/index.html") {
        std::string body = headOnly ? "" : std::string(kPlayerHtml);
        char hdr[256];
        snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                 "Content-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                 strlen(kPlayerHtml));
        SendAll(s, hdr, strlen(hdr));
        if (!body.empty()) SendAll(s, body.data(), body.size());
    } else if (sub == "/playlist.json") {
        SendText(s, 200, "OK", PlaylistJson(), "application/json; charset=utf-8");
    } else if (sub == "/heartbeat") {
        g_lastBeat = (long long)GetTickCount64();
        g_byeAt = 0;
        SendText(s, 200, "OK", "ok", "text/plain");
    } else if (sub == "/bye") {
        if (g_byeAt == 0) g_byeAt = (long long)GetTickCount64();
        SendText(s, 200, "OK", "bye", "text/plain");
    } else if (sub == "/open-caption-settings") {
        // Token already verified above. POST only, fixed target page only:
        // no URL/command parameters are read from the request at all.
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else if (OpenCaptionSettings()) {
            SendText(s, 200, "OK", "{\"ok\":true}", "application/json; charset=utf-8");
        } else {
            SendText(s, 500, "Internal Server Error", "{\"ok\":false}",
                     "application/json; charset=utf-8");
        }
    } else if (sub.rfind("/media/", 0) == 0) {
        size_t idx = (size_t)strtoull(sub.c_str() + 7, nullptr, 10);
        ServeMedia(s, idx, HeaderValue(req, "Range"), headOnly);
    } else {
        SendText(s, 404, "Not Found", "not found", "text/plain");
    }
    shutdown(s, SD_SEND);
    closesocket(s);
}
static SOCKET StartServer(int& outPort) {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return INVALID_SOCKET;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;  // ephemeral
    if (bind(ls, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(ls, 64) != 0) {
        closesocket(ls); return INVALID_SOCKET;
    }
    sockaddr_in bound{}; int bl = sizeof(bound);
    getsockname(ls, (sockaddr*)&bound, &bl);
    outPort = ntohs(bound.sin_port);
    std::thread([ls]() {
        for (;;) {
            SOCKET c = accept(ls, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            std::thread(HandleClient, c).detach();
        }
    }).detach();
    return ls;
}
static std::string MakeToken() {
    unsigned char b[16];
    HCRYPTPROV prov = 0;
    if (CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL,
                             CRYPT_VERIFYCONTEXT | CRYPT_SILENT)) {
        CryptGenRandom(prov, sizeof(b), b);
        CryptReleaseContext(prov, 0);
    } else {
        srand((unsigned)(GetTickCount64() ^ GetCurrentProcessId()));
        for (auto& x : b) x = (unsigned char)rand();
    }
    char hex[33];
    for (int i = 0; i < 16; i++) snprintf(hex + i * 2, 3, "%02x", b[i]);
    return std::string(hex, 32);
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--selftest") { g_selfTest = true; continue; }
        if (a.rfind(L"--selftest-info=", 0) == 0) {
            g_selfTest = true;
            g_selfTestInfoPath = a.substr(16);
            continue;
        }
        if (IsMediaExt(a) && FileExistsW(a)) g_files.push_back(a);
    }

    g_chromePath = FindChrome();
    g_profileDir = ProfileDir();
    g_token = MakeToken();
    int port = 0;
    SOCKET server = StartServer(port);
    if (server == INVALID_SOCKET) {
        if (!g_selfTest)
            MessageBoxW(nullptr, L"로컬 서버를 시작하지 못했습니다.",
                        L"EasyPlayer", MB_OK | MB_ICONERROR);
        return 1;
    }
    long long startTick = (long long)GetTickCount64();
    g_lastBeat = startTick;

    if (g_selfTest) {
        AttachConsole(ATTACH_PARENT_PROCESS);
        FILE* f = nullptr;
        freopen_s(&f, "CONOUT$", "w", stdout);
        printf("PORT=%d TOKEN=%s\n", port, g_token.c_str());
        fflush(stdout);
        if (!g_selfTestInfoPath.empty()) {
            HANDLE h = CreateFileW(g_selfTestInfoPath.c_str(), GENERIC_WRITE, 0,
                                   nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                char line[128];
                int n = snprintf(line, sizeof(line), "PORT=%d TOKEN=%s\n", port, g_token.c_str());
                DWORD written = 0;
                WriteFile(h, line, (DWORD)n, &written, nullptr);
                CloseHandle(h);
            }
        }
    } else {
        RegisterOpenWith();
        std::wstring chrome = g_chromePath;
        if (chrome.empty()) {
            MessageBoxW(nullptr,
                L"Google Chrome을 찾을 수 없습니다.\n\n"
                L"EasyPlayer는 크롬의 실시간 자막/실시간 번역 기능으로 자동 번역 자막을 띄웁니다.\n"
                L"먼저 Google Chrome을 설치한 뒤 다시 실행해 주세요.\n"
                L"(https://www.google.com/chrome)",
                L"EasyPlayer - 크롬이 필요합니다", MB_OK | MB_ICONWARNING);
            return 2;
        }
        std::wstring profile = g_profileDir;
        SeedProfileIfNew(profile);
        std::wstring url = L"http://127.0.0.1:" + std::to_wstring(port) + L"/" +
                           Utf8ToWide(g_token) + L"/";
        std::wstring cmd = L"\"" + chrome + L"\" --app=" + url +
            L" --user-data-dir=\"" + profile + L"\"" +
            L" --no-first-run --no-default-browser-check --window-size=1280,800";
        STARTUPINFOW si{}; si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(L'\0');
        if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                            0, nullptr, nullptr, &si, &pi)) {
            MessageBoxW(nullptr, L"크롬을 실행하지 못했습니다.",
                        L"EasyPlayer", MB_OK | MB_ICONERROR);
            return 3;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    // Lifetime: page heartbeat every 5s. Exit when the page is gone.
    // Chrome may hand off to an existing process and the launcher process
    // we spawned may exit immediately, so we must NOT tie our life to it.
    for (;;) {
        Sleep(500);
        long long now = (long long)GetTickCount64();
        long long bye = g_byeAt.load();
        if (bye != 0 && now - bye > 3000) break;                 // page closed
        if (now - startTick > 60000 && now - g_lastBeat.load() > 45000) break;
        if (g_selfTest && now - startTick > 180000) break;       // safety
    }
    closesocket(server);
    WSACleanup();
    return 0;
}
