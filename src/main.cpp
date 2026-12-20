// testplayer prototype: native video (libmpv) + audio-only Chrome live caption.
// See GEMINI.md for design decisions and the two open questions this tests.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wincrypt.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "comctl32.lib")

// ---------- small helpers ----------
static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
static std::wstring ExeDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p = buf;
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}
static bool FileExists(const std::wstring& p) {
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}
static double JsonNum(const std::string& s, const char* key, double def) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = s.find(k);
    if (p == std::string::npos) return def;
    p = s.find(':', p + k.size());
    if (p == std::string::npos) return def;
    return strtod(s.c_str() + p + 1, nullptr);
}
static bool JsonBool(const std::string& s, const char* key, bool def) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = s.find(k);
    if (p == std::string::npos) return def;
    p = s.find(':', p + k.size());
    if (p == std::string::npos) return def;
    while (p + 1 < s.size() && (s[p + 1] == ' ' || s[p + 1] == '\t')) p++;
    if (s.compare(p + 1, 4, "true") == 0) return true;
    if (s.compare(p + 1, 5, "false") == 0) return false;
    return def;
}
static std::string JsonStr(const std::string& s, const char* key) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = s.find(k);
    if (p == std::string::npos) return "";
    p = s.find(':', p + k.size());
    if (p == std::string::npos) return "";
    p = s.find('"', p);
    if (p == std::string::npos) return "";
    size_t e = s.find('"', p + 1);
    return e == std::string::npos ? "" : s.substr(p + 1, e - p - 1);
}
static std::string FmtTime(double sec) {
    if (sec < 0 || !std::isfinite(sec)) sec = 0;
    int t = (int)sec;
    char b[32];
    if (t >= 3600) snprintf(b, sizeof b, "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
    else snprintf(b, sizeof b, "%d:%02d", t / 60, t % 60);
    return b;
}
static long long NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---------- libmpv (dynamic load, no import lib) ----------
struct mpv_handle;
typedef struct mpv_event {
    int event_id;
    int error;
    unsigned long long reply_userdata;
    void* data;
} mpv_event;
typedef mpv_handle* (*PFN_mpv_create)(void);
typedef int (*PFN_mpv_initialize)(mpv_handle*);
typedef int (*PFN_mpv_set_option_string)(mpv_handle*, const char*, const char*);
typedef int (*PFN_mpv_set_property_string)(mpv_handle*, const char*, const char*);
typedef int (*PFN_mpv_get_property)(mpv_handle*, const char*, int, void*);
typedef int (*PFN_mpv_command)(mpv_handle*, const char**);
typedef mpv_event* (*PFN_mpv_wait_event)(mpv_handle*, double);
typedef void (*PFN_mpv_terminate_destroy)(mpv_handle*);
typedef const char* (*PFN_mpv_error_string)(int);
enum { MPV_FORMAT_FLAG = 3, MPV_FORMAT_DOUBLE = 5 };
enum { MPV_EVENT_NONE = 0, MPV_EVENT_SHUTDOWN = 1, MPV_EVENT_END_FILE = 7, MPV_EVENT_FILE_LOADED = 8 };

struct Mpv {
    HMODULE dll = nullptr;
    mpv_handle* h = nullptr;
    PFN_mpv_create create = nullptr;
    PFN_mpv_initialize initialize = nullptr;
    PFN_mpv_set_option_string set_option = nullptr;
    PFN_mpv_set_property_string set_prop = nullptr;
    PFN_mpv_get_property get_prop = nullptr;
    PFN_mpv_command command = nullptr;
    PFN_mpv_wait_event wait_event = nullptr;
    PFN_mpv_terminate_destroy destroy = nullptr;
    PFN_mpv_error_string error_string = nullptr;

    bool LoadDll(std::wstring& err) {
        std::wstring path = ExeDir() + L"\\libmpv-2.dll";
        dll = LoadLibraryW(path.c_str());
        if (!dll) { err = L"libmpv-2.dll을 찾을 수 없음: " + path; return false; }
        auto get = [&](const char* n) { return GetProcAddress(dll, n); };
        create = (PFN_mpv_create)get("mpv_create");
        initialize = (PFN_mpv_initialize)get("mpv_initialize");
        set_option = (PFN_mpv_set_option_string)get("mpv_set_option_string");
        set_prop = (PFN_mpv_set_property_string)get("mpv_set_property_string");
        get_prop = (PFN_mpv_get_property)get("mpv_get_property");
        command = (PFN_mpv_command)get("mpv_command");
        wait_event = (PFN_mpv_wait_event)get("mpv_wait_event");
        destroy = (PFN_mpv_terminate_destroy)get("mpv_terminate_destroy");
        error_string = (PFN_mpv_error_string)get("mpv_error_string");
        if (!create || !initialize || !set_option || !set_prop || !get_prop || !command || !wait_event || !destroy) {
            err = L"libmpv-2.dll에서 필요한 함수를 찾을 수 없음";
            return false;
        }
        return true;
    }
    bool Init(HWND wid, bool nullVo, std::wstring& err) {
        h = create();
        if (!h) { err = L"mpv_create 실패"; return false; }
        set_option(h, "terminal", "no");
        set_option(h, "osc", "no");
        set_option(h, "input-default-bindings", "no");
        set_option(h, "input-vo-keyboard", "no");
        set_option(h, "keep-open", "yes");
        set_option(h, "hwdec", "auto-safe");
        if (nullVo) {
            set_option(h, "vo", "null");
            set_option(h, "ao", "null");
        } else if (wid) {
            char b[32];
            snprintf(b, sizeof b, "%lld", (long long)(intptr_t)wid);
            set_option(h, "wid", b);
        }
        int r = initialize(h);
        if (r < 0) {
            err = L"mpv_initialize 실패: " + Utf8ToWide(error_string ? error_string(r) : "?");
            return false;
        }
        return true;
    }
    double GetDouble(const char* name, double def = 0) {
        if (!h) return def;
        double v = def;
        return get_prop(h, name, MPV_FORMAT_DOUBLE, &v) < 0 ? def : v;
    }
    bool GetFlag(const char* name, bool def = false) {
        if (!h) return def;
        int v = def ? 1 : 0;
        return get_prop(h, name, MPV_FORMAT_FLAG, &v) < 0 ? def : v != 0;
    }
    void SetProp(const char* name, const std::string& v) { if (h) set_prop(h, name, v.c_str()); }
    void Cmd(std::vector<std::string> args) {
        if (!h) return;
        std::vector<const char*> a;
        for (auto& s : args) a.push_back(s.c_str());
        a.push_back(nullptr);
        command(h, a.data());
    }
    void Shutdown() {
        if (h) { destroy(h); h = nullptr; }
    }
};
static Mpv g_mpv;

// ---------- shared state ----------
struct State {
    std::mutex mu;
    std::wstring file;          // current media path
    bool hasFile = false;
    // chrome audio report
    bool chromeConnected = false;
    double chromePos = 0;
    bool chromePaused = true;
    long long chromeReportMs = 0;
    std::string chromeErr;      // audio page playback error, if any
    // user settings
    double volume = 0.8;        // 0..1
    bool chromeMuted = false;   // false: chrome audible + mpv muted (default)
    int chromeWindowMode = 0;   // 0 show, 1 minimize, 2 hide
    int corrections = 0;
};
static State g_st;
static std::string g_token;
static int g_port = 0;
static std::atomic<bool> g_running{true};
static HWND g_main = nullptr;
static HWND g_video = nullptr;

// ---------- HTTP server (127.0.0.1, token) ----------
static std::mutex g_sseMu;
static std::vector<SOCKET> g_sseClients;

static bool SendAll(SOCKET s, const char* data, size_t len) {
    while (len > 0) {
        int n = send(s, data, (int)std::min(len, (size_t)65536), 0);
        if (n <= 0) return false;
        data += n; len -= (size_t)n;
    }
    return true;
}
static bool SendAll(SOCKET s, const std::string& str) { return SendAll(s, str.data(), str.size()); }

// Send a command JSON to the chrome audio page via SSE.
static void BroadcastCmd(const std::string& json) {
    std::string msg = "data: " + json + "\n\n";
    std::lock_guard<std::mutex> lk(g_sseMu);
    std::vector<SOCKET> alive;
    for (SOCKET s : g_sseClients) {
        if (SendAll(s, msg)) alive.push_back(s);
        else closesocket(s);
    }
    g_sseClients.swap(alive);
}

static std::string AudioPageHtml() {
    return R"HTML(<!DOCTYPE html>
<html lang="ko"><head><meta charset="utf-8">
<title>TestPlayer 음성</title>
<style>
body{font-family:'Malgun Gothic',sans-serif;background:#1b1e24;color:#e8ecf1;margin:0;padding:20px}
h1{font-size:18px;margin:0 0 6px}
p{color:#9fb0c3;font-size:13px;line-height:1.6}
#status{font-size:15px;background:#242a33;border:1px solid #39424f;border-radius:8px;padding:14px;margin-top:14px;white-space:pre-line}
</style></head><body>
<h1>TestPlayer 음성 (자막용)</h1>
<p>이 창에서 재생되는 소리를 크롬 실시간 자막이 듣습니다. 자막 버블이 이 창 위에 뜨는지,
음소거/최소화/숨김 상태에서도 뜨는지가 시험 항목입니다. 이 창은 닫지 마세요.</p>
<div id="status">연결 중…</div>
<audio id="au" preload="auto"></audio>
<script>
const token = new URLSearchParams(location.search).get('token') || '';
const au = document.getElementById('au');
const statusEl = document.getElementById('status');
let offset = 0, wantPlay = false, rate = 1, vol = 0.8, muted = false, loaded = false, playErr = '';
function tryPlay(){ const pr = au.play(); if (pr) pr.then(()=>{ playErr=''; }).catch(e=>{ playErr = '재생 시작 실패: ' + e.name; }); }
function applyVol(){ au.volume = vol; au.muted = muted; }
function loadAt(pos, play){
  offset = pos; loaded = true; wantPlay = play;
  au.src = '/audio?token=' + encodeURIComponent(token) + '&start=' + pos.toFixed(3) + '&t=' + Date.now();
  au.playbackRate = rate; applyVol();
  if (play) tryPlay();
}
const es = new EventSource('/events?token=' + encodeURIComponent(token));
es.onmessage = (e) => {
  let c; try { c = JSON.parse(e.data); } catch(_) { return; }
  if (c.cmd === 'load') { if (typeof c.volume === 'number') vol = c.volume; if (typeof c.muted === 'boolean') muted = c.muted; if (typeof c.rate === 'number') rate = c.rate; loadAt(c.pos || 0, !!c.playing); }
  else if (c.cmd === 'seek') { loadAt(c.pos || 0, wantPlay); }
  else if (c.cmd === 'play') { wantPlay = true; if (!loaded) loadAt(c.pos || 0, true); else tryPlay(); }
  else if (c.cmd === 'pause') { wantPlay = false; au.pause(); }
  else if (c.cmd === 'rate') { rate = c.rate || 1; au.playbackRate = rate; }
  else if (c.cmd === 'volume') { vol = c.volume; applyVol(); }
  else if (c.cmd === 'mute') { muted = !!c.muted; applyVol(); }
};
setInterval(() => {
  const pos = loaded ? offset + (au.currentTime || 0) : 0;
  statusEl.textContent =
    '상태: ' + (!loaded ? '파일 대기 중' : (au.paused ? '일시정지' : '재생 중')) + '\n' +
    '음성 위치: ' + pos.toFixed(1) + '초\n' +
    '음소거: ' + (muted ? '켜짐 (자막이 듣는지 시험 중)' : '꺼짐') + ' / 볼륨 ' + Math.round(vol * 100) + '%\n' +
    '오디오 상태: readyState=' + au.readyState + ' networkState=' + au.networkState +
    (au.error ? ' 오류코드=' + au.error.code : '') + (playErr ? '\n' + playErr : '');
  fetch('/report?token=' + encodeURIComponent(token), {
    method: 'POST', headers: {'Content-Type': 'application/json'},
    body: JSON.stringify({pos: pos, paused: au.paused, loaded: loaded, err: playErr})
  }).catch(()=>{});
}, 500);
</script></body></html>)HTML";
}

static std::string GetQueryParam(const std::string& path, const std::string& key) {
    size_t p = path.find(key + "=");
    if (p == std::string::npos) return "";
    p += key.size() + 1;
    size_t e = path.find_first_of("& ", p);
    return path.substr(p, e == std::string::npos ? std::string::npos : e - p);
}

// Stream audio-only MP3 from ffmpeg (loudnorm) starting at `start` seconds.
static void ServeAudio(SOCKET s, double start) {
    std::wstring file;
    { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; }
    if (file.empty()) {
        SendAll(s, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    std::wstring ffmpeg = ExeDir() + L"\\ffmpeg.exe";
    if (!FileExists(ffmpeg)) ffmpeg = L"ffmpeg.exe";
    wchar_t startBuf[64];
    swprintf(startBuf, 64, L"%.3f", start);
    std::wstring cmd = L"\"" + ffmpeg + L"\" -hide_banner -loglevel error -ss " + startBuf +
        L" -i \"" + file + L"\" -vn -af loudnorm=I=-16:TP=-1.5:LRA=11 -ac 2 -ar 48000"
        L" -c:a libmp3lame -b:a 192k -f mp3 -";
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        SendAll(s, "HTTP/1.1 500 Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        SendAll(s, "HTTP/1.1 500 Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    SendAll(s, "HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n");
    char buf[65536];
    DWORD got = 0;
    while (ReadFile(rd, buf, sizeof buf, &got, nullptr) && got > 0) {
        if (!SendAll(s, buf, got)) break;  // client went away (seek etc.)
    }
    CloseHandle(rd);
    TerminateProcess(pi.hProcess, 0);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

static void HandleConn(SOCKET s) {
    // read request head
    std::string req;
    char buf[8192];
    size_t headEnd = std::string::npos;
    while (req.size() < 65536 && (headEnd = req.find("\r\n\r\n")) == std::string::npos) {
        int n = recv(s, buf, sizeof buf, 0);
        if (n <= 0) { closesocket(s); return; }
        req.append(buf, (size_t)n);
    }
    if (headEnd == std::string::npos) { closesocket(s); return; }
    std::string head = req.substr(0, headEnd);
    std::string body = req.substr(headEnd + 4);
    // content-length body
    size_t cl = 0;
    {
        std::string low = head;
        for (auto& c : low) c = (char)tolower((unsigned char)c);
        size_t p = low.find("content-length:");
        if (p != std::string::npos) cl = (size_t)strtoull(low.c_str() + p + 15, nullptr, 10);
    }
    while (body.size() < cl) {
        int n = recv(s, buf, sizeof buf, 0);
        if (n <= 0) break;
        body.append(buf, (size_t)n);
    }
    // request line
    std::string method, path;
    {
        size_t sp1 = head.find(' ');
        size_t sp2 = head.find(' ', sp1 == std::string::npos ? 0 : sp1 + 1);
        if (sp1 != std::string::npos && sp2 != std::string::npos) {
            method = head.substr(0, sp1);
            path = head.substr(sp1 + 1, sp2 - sp1 - 1);
        }
    }
    std::string route = path.substr(0, path.find('?'));
    bool authed = GetQueryParam(path, "token") == g_token;
    if (!authed) {
        SendAll(s, "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        closesocket(s);
        return;
    }
    if (route == "/" || route == "/audio-page") {
        std::string html = AudioPageHtml();
        char h[256];
        snprintf(h, sizeof h, "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", html.size());
        SendAll(s, h);
        SendAll(s, html);
        closesocket(s);
    } else if (route == "/events") {
        SendAll(s, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\nConnection: keep-alive\r\n\r\n");
        {
            std::lock_guard<std::mutex> lk(g_sseMu);
            g_sseClients.push_back(s);
            std::lock_guard<std::mutex> lk2(g_st.mu);
            g_st.chromeConnected = true;
        }
        // If a file is already loaded, tell the page to start.
        std::wstring file; double vol; bool muted;
        { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; vol = g_st.volume; muted = g_st.chromeMuted; }
        if (!file.empty()) {
            double pos = g_mpv.GetDouble("time-pos", 0);
            bool paused = g_mpv.GetFlag("pause", false);
            char j[256];
            snprintf(j, sizeof j, "{\"cmd\":\"load\",\"pos\":%.3f,\"playing\":%s,\"volume\":%.3f,\"muted\":%s,\"rate\":%.3f}",
                     pos, paused ? "false" : "true", vol, muted ? "true" : "false", g_mpv.GetDouble("speed", 1));
            BroadcastCmd(j);
        }
        // socket stays open in g_sseClients; BroadcastCmd cleans up dead ones
    } else if (route == "/audio") {
        double start = strtod(GetQueryParam(path, "start").c_str(), nullptr);
        ServeAudio(s, start < 0 ? 0 : start);
        closesocket(s);
    } else if (route == "/report" && method == "POST") {
        std::lock_guard<std::mutex> lk(g_st.mu);
        g_st.chromePos = JsonNum(body, "pos", g_st.chromePos);
        g_st.chromePaused = JsonBool(body, "paused", g_st.chromePaused);
        g_st.chromeReportMs = NowMs();
        g_st.chromeErr = JsonStr(body, "err");
        g_st.chromeConnected = true;
        SendAll(s, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
        closesocket(s);
    } else if (route == "/state") {
        std::string j;
        {
            std::lock_guard<std::mutex> lk(g_st.mu);
            char b[512];
            snprintf(b, sizeof b,
                     "{\"hasFile\":%s,\"chromeConnected\":%s,\"chromePos\":%.3f,\"chromePaused\":%s,"
                     "\"chromeMuted\":%s,\"volume\":%.3f,\"corrections\":%d,\"mpvPos\":%.3f,\"mpvPaused\":%s}",
                     g_st.hasFile ? "true" : "false", g_st.chromeConnected ? "true" : "false",
                     g_st.chromePos, g_st.chromePaused ? "true" : "false",
                     g_st.chromeMuted ? "true" : "false", g_st.volume, g_st.corrections,
                     g_mpv.GetDouble("time-pos", 0), g_mpv.GetFlag("pause", false) ? "true" : "false");
            j = b;
        }
        char h[256];
        snprintf(h, sizeof h, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", j.size());
        SendAll(s, h);
        SendAll(s, j);
        closesocket(s);
    } else {
        SendAll(s, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        closesocket(s);
    }
}

static bool StartServer() {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    // token
    unsigned char rb[16];
    HCRYPTPROV prov = 0;
    if (CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        CryptGenRandom(prov, sizeof rb, rb);
        CryptReleaseContext(prov, 0);
    } else {
        srand((unsigned)NowMs());
        for (auto& b : rb) b = (unsigned char)rand();
    }
    char tok[33];
    for (int i = 0; i < 16; i++) snprintf(tok + i * 2, 3, "%02x", rb[i]);
    g_token = tok;

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(ls, (sockaddr*)&addr, sizeof addr) != 0 || listen(ls, 16) != 0) {
        closesocket(ls);
        return false;
    }
    int alen = sizeof addr;
    getsockname(ls, (sockaddr*)&addr, &alen);
    g_port = ntohs(addr.sin_port);
    std::thread([ls]() {
        while (g_running) {
            SOCKET s = accept(ls, nullptr, nullptr);
            if (s == INVALID_SOCKET) break;
            std::thread(HandleConn, s).detach();
        }
        closesocket(ls);
    }).detach();
    return true;
}

// ---------- Chrome (audio window) ----------
static std::wstring FindChrome() {
    // registry App Paths
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\chrome.exe",
                      0, KEY_READ, &key) == ERROR_SUCCESS) {
        wchar_t buf[MAX_PATH];
        DWORD sz = sizeof buf;
        if (RegQueryValueExW(key, nullptr, nullptr, nullptr, (BYTE*)buf, &sz) == ERROR_SUCCESS && FileExists(buf)) {
            RegCloseKey(key);
            return buf;
        }
        RegCloseKey(key);
    }
    const wchar_t* cands[] = {
        L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
        L"C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
    };
    for (auto c : cands) if (FileExists(c)) return c;
    wchar_t local[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local))) {
        std::wstring p = std::wstring(local) + L"\\Google\\Chrome\\Application\\chrome.exe";
        if (FileExists(p)) return p;
    }
    return L"";
}

static std::wstring ChromeProfileDir() {
    wchar_t local[MAX_PATH];
    SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local);
    return std::wstring(local) + L"\\TestPlayer\\ChromeProfile";
}

// Seed live caption/translate preferences only when the profile is first created.
static void SeedChromeProfile() {
    std::wstring dir = ChromeProfileDir();
    std::wstring def = dir + L"\\Default";
    std::wstring pref = def + L"\\Preferences";
    if (FileExists(pref)) return;
    SHCreateDirectoryExW(nullptr, def.c_str(), nullptr);
    const char* json =
        "{\"accessibility\":{\"captions\":{"
        "\"live_caption_enabled\":true,"
        "\"live_caption_language\":\"ko-KR\","
        "\"live_translate_enabled\":true,"
        "\"live_translate_target_language\":\"ko\""
        "}}}";
    HANDLE f = CreateFileW(pref.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(f, json, (DWORD)strlen(json), &w, nullptr);
        CloseHandle(f);
    }
}

static bool LaunchChrome(std::wstring& err) {
    std::wstring chrome = FindChrome();
    if (chrome.empty()) { err = L"Google Chrome을 찾을 수 없음"; return false; }
    SeedChromeProfile();
    char url[256];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/audio-page?token=%s", g_port, g_token.c_str());
    std::wstring cmd = L"\"" + chrome + L"\" --app=" + Utf8ToWide(url) +
        L" --user-data-dir=\"" + ChromeProfileDir() + L"\"" +
        L" --remote-debugging-port=0"
        L" --autoplay-policy=no-user-gesture-required"
        L" --no-first-run --no-default-browser-check"
        L" --window-size=560,420 --window-position=80,80";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        err = L"Chrome 실행 실패";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

static HWND FindChromeWindow() {
    struct Ctx { HWND found = nullptr; };
    Ctx ctx;
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = (Ctx*)lp;
        if (hwnd == g_main) return TRUE;
        wchar_t title[256], cls[128];
        GetWindowTextW(hwnd, title, 256);
        GetClassNameW(hwnd, cls, 128);
        if (wcsstr(title, L"TestPlayer") && wcsstr(cls, L"Chrome_WidgetWin")) {
            c->found = hwnd;
            return FALSE;
        }
        return TRUE;
    }, (LPARAM)&ctx);
    return ctx.found;
}

static void ApplyChromeWindowMode() {
    HWND hwnd = FindChromeWindow();
    if (!hwnd) return;
    int mode;
    { std::lock_guard<std::mutex> lk(g_st.mu); mode = g_st.chromeWindowMode; }
    if (mode == 0) {
        ShowWindow(hwnd, SW_RESTORE);
        SetForegroundWindow(hwnd);
    } else if (mode == 1) {
        ShowWindow(hwnd, SW_MINIMIZE);
    } else {
        ShowWindow(hwnd, SW_HIDE);
    }
}


// ---------- caption settings (DevTools endpoint) ----------
// Chrome silently drops chrome:// URLs passed on the command line
// (verified in EasyPlayer, 2026-12-20), so the accessibility page is
// opened through the running instance's DevTools HTTP endpoint.
// The endpoint is keep-alive, so responses are framed by
// Content-Length / chunked and returned as soon as the body is
// complete (reading until close burned the full timeout per request).
static bool CdpResponseComplete(const std::string& r) {
    size_t headEnd = r.find("\r\n\r\n");
    if (headEnd == std::string::npos) return false;
    std::string head = r.substr(0, headEnd);
    for (auto& c : head) c = (char)tolower((unsigned char)c);
    size_t bodyLen = r.size() - (headEnd + 4);
    size_t cl = head.find("content-length:");
    if (cl != std::string::npos) {
        long long want = atoll(head.c_str() + cl + 15);
        return want >= 0 && (long long)bodyLen >= want;
    }
    if (head.find("transfer-encoding:") != std::string::npos &&
        head.find("chunked") != std::string::npos)
        return r.size() >= 5 && r.compare(r.size() - 5, 5, "0\r\n\r\n") == 0;
    return false;
}
static bool CdpHttp(int port, const char* method, const std::string& path,
                    std::string& response) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    DWORD timeout = 3000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)port);
    bool ok = false;
    if (connect(s, (sockaddr*)&addr, sizeof(addr)) == 0) {
        std::string req = std::string(method) + " " + path +
            " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"
            "Content-Length: 0\r\n\r\n";
        if (SendAll(s, req)) {
            response.clear();
            char buf[8192];
            for (;;) {
                int n = recv(s, buf, sizeof(buf), 0);
                if (n <= 0) break;
                response.append(buf, (size_t)n);
                if (response.size() > 1024 * 1024) break;
                if (CdpResponseComplete(response)) break;
            }
            ok = response.find(" 200 ") != std::string::npos;
        }
    }
    closesocket(s);
    return ok;
}
static int ReadDevToolsPort(const std::wstring& profile) {
    std::wstring path = profile + L"\\DevToolsActivePort";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    char buf[128] = {};
    DWORD read = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &read, nullptr);
    CloseHandle(h);
    int port = atoi(buf);
    return (port > 0 && port < 65536) ? port : 0;
}
static bool OpenCaptionSettingsViaCdp(const std::wstring& profile) {
    int port = ReadDevToolsPort(profile);
    if (port == 0) return false;
    std::string list;
    if (CdpHttp(port, "GET", "/json/list", list)) {
        size_t upos = list.find("\"url\": \"chrome://settings/accessibility");
        if (upos != std::string::npos) {
            size_t obj = list.rfind('{', upos);
            size_t ipos = (obj == std::string::npos)
                              ? std::string::npos
                              : list.find("\"id\": \"", obj);
            if (ipos != std::string::npos && ipos < upos) {
                size_t begin = ipos + 7;
                size_t end = list.find('"', begin);
                if (end != std::string::npos) {
                    std::string act;
                    if (CdpHttp(port, "GET",
                                "/json/activate/" + list.substr(begin, end - begin),
                                act) &&
                        act.find("Target activated") != std::string::npos)
                        return true;
                }
            }
        }
    }
    std::string created;
    return CdpHttp(port, "PUT",
                   "/json/new?chrome://settings/accessibility", created) &&
           created.find("chrome://settings/accessibility") != std::string::npos;
}
static bool OpenCaptionSettings() {
    std::wstring profile = ChromeProfileDir();
    for (int attempt = 0; attempt < 3; attempt++) {
        if (OpenCaptionSettingsViaCdp(profile)) return true;
        Sleep(400);
    }
    // Chrome may not be running (closed by the user) or the port file
    // may be stale: relaunch the audio window, then retry once.
    std::wstring err;
    if (!LaunchChrome(err)) return false;
    for (int attempt = 0; attempt < 10; attempt++) {
        Sleep(500);
        if (OpenCaptionSettingsViaCdp(profile)) return true;
    }
    return false;
}

// ---------- playback / sync ----------
static std::atomic<bool> g_pendingStart{false};
static long long g_pendingStartMs = 0;
static long long g_lastCorrectionMs = 0;
static long long g_lastSeekMs = 0;

static void SendLoadCmd(double pos, bool playing) {
    double vol; bool muted;
    { std::lock_guard<std::mutex> lk(g_st.mu); vol = g_st.volume; muted = g_st.chromeMuted; }
    char j[256];
    snprintf(j, sizeof j, "{\"cmd\":\"load\",\"pos\":%.3f,\"playing\":%s,\"volume\":%.3f,\"muted\":%s,\"rate\":%.3f}",
             pos, playing ? "true" : "false", vol, muted ? "true" : "false", g_mpv.GetDouble("speed", 1));
    BroadcastCmd(j);
}

static void LoadFile(const std::wstring& path) {
    {
        std::lock_guard<std::mutex> lk(g_st.mu);
        g_st.file = path;
        g_st.hasFile = true;
        g_st.chromePos = 0;
        g_st.chromePaused = true;
        g_st.corrections = 0;
    }
    // Handshake: open mpv paused, start chrome audio, then start mpv at chrome's position.
    g_mpv.SetProp("pause", "yes");
    g_mpv.Cmd({"loadfile", WideToUtf8(path), "replace"});
    bool chromeMuted;
    { std::lock_guard<std::mutex> lk(g_st.mu); chromeMuted = g_st.chromeMuted; }
    g_mpv.SetProp("mute", chromeMuted ? "no" : "yes");
    SendLoadCmd(0, true);
    g_pendingStart = true;
    g_pendingStartMs = NowMs();
    g_lastCorrectionMs = NowMs();
    if (g_main) {
        std::wstring name = path;
        size_t p = name.find_last_of(L"\\/");
        if (p != std::wstring::npos) name = name.substr(p + 1);
        SetWindowTextW(g_main, (L"testplayer - " + name).c_str());
    }
}

static void TogglePlay() {
    bool paused = g_mpv.GetFlag("pause", false);
    g_mpv.SetProp("pause", paused ? "no" : "yes");
    if (paused) {
        char j[128];
        snprintf(j, sizeof j, "{\"cmd\":\"play\",\"pos\":%.3f}", g_mpv.GetDouble("time-pos", 0));
        BroadcastCmd(j);
        g_lastCorrectionMs = NowMs();
    } else {
        BroadcastCmd("{\"cmd\":\"pause\"}");
    }
}

static void SeekTo(double pos) {
    if (pos < 0) pos = 0;
    char b[64];
    snprintf(b, sizeof b, "%.3f", pos);
    g_mpv.Cmd({"seek", b, "absolute"});
    char j[128];
    snprintf(j, sizeof j, "{\"cmd\":\"seek\",\"pos\":%.3f}", pos);
    BroadcastCmd(j);
    g_lastSeekMs = NowMs();
    g_lastCorrectionMs = NowMs();
}

static void SeekRel(double delta) {
    SeekTo(g_mpv.GetDouble("time-pos", 0) + delta);
}

static void ApplyVolume() {
    double vol; bool chromeMuted;
    { std::lock_guard<std::mutex> lk(g_st.mu); vol = g_st.volume; chromeMuted = g_st.chromeMuted; }
    char b[64];
    snprintf(b, sizeof b, "%.1f", vol * 100.0);
    g_mpv.SetProp("volume", b);
    g_mpv.SetProp("mute", chromeMuted ? "no" : "yes");
    char j[160];
    snprintf(j, sizeof j, "{\"cmd\":\"volume\",\"volume\":%.3f}", vol);
    BroadcastCmd(j);
    snprintf(j, sizeof j, "{\"cmd\":\"mute\",\"muted\":%s}", chromeMuted ? "true" : "false");
    BroadcastCmd(j);
}

// Called every 500ms from the main window timer.
static void SyncTick() {
    bool hasFile;
    { std::lock_guard<std::mutex> lk(g_st.mu); hasFile = g_st.hasFile; }
    if (!hasFile) return;
    double mpvPos = g_mpv.GetDouble("time-pos", 0);
    bool mpvPaused = g_mpv.GetFlag("pause", false);
    double chromePos; bool chromePaused; bool connected; long long reportMs;
    {
        std::lock_guard<std::mutex> lk(g_st.mu);
        chromePos = g_st.chromePos; chromePaused = g_st.chromePaused;
        connected = g_st.chromeConnected; reportMs = g_st.chromeReportMs;
    }
    long long now = NowMs();

    if (g_pendingStart) {
        bool chromePlaying = connected && !chromePaused && reportMs > g_pendingStartMs;
        if (chromePlaying) {
            // align mpv to where the audio actually is, then start
            char b[64];
            snprintf(b, sizeof b, "%.3f", chromePos);
            g_mpv.Cmd({"seek", b, "absolute"});
            g_mpv.SetProp("pause", "no");
            g_pendingStart = false;
            g_lastCorrectionMs = now;
        } else if (now - g_pendingStartMs > 5000) {
            g_mpv.SetProp("pause", "no");  // chrome not reporting; don't stay stuck
            g_pendingStart = false;
            g_lastCorrectionMs = now;
        }
        return;
    }

    if (!connected || now - reportMs > 3000) return;

    // pause state mismatch
    if (mpvPaused && !chromePaused) {
        BroadcastCmd("{\"cmd\":\"pause\"}");
        return;
    }
    if (!mpvPaused && chromePaused && now - g_lastSeekMs > 1500) {
        char j[128];
        snprintf(j, sizeof j, "{\"cmd\":\"play\",\"pos\":%.3f}", mpvPos);
        BroadcastCmd(j);
        g_lastCorrectionMs = now;
        return;
    }
    // drift correction
    if (!mpvPaused && !chromePaused) {
        double diff = chromePos - mpvPos;
        if (std::fabs(diff) > 0.8 && now - g_lastCorrectionMs > 2500 && now - g_lastSeekMs > 1500) {
            char j[128];
            snprintf(j, sizeof j, "{\"cmd\":\"seek\",\"pos\":%.3f}", mpvPos);
            BroadcastCmd(j);
            g_lastCorrectionMs = now;
            std::lock_guard<std::mutex> lk(g_st.mu);
            g_st.corrections++;
        }
    }
}

// ---------- UI ----------
enum {
    ID_OPEN = 1001, ID_PLAY, ID_BACK, ID_FWD, ID_FULL,
    ID_CHROME_MUTE, ID_CHROME_WIN, ID_CAPTION_SETTINGS, ID_SEEK, ID_VOL, ID_STATUS, ID_TIME
};
static HWND g_btnPlay = nullptr, g_btnMute = nullptr, g_btnChromeWin = nullptr, g_btnCaption = nullptr;
static std::atomic<bool> g_captionOpening{false};
static HWND g_seek = nullptr, g_vol = nullptr, g_status = nullptr, g_time = nullptr;
static bool g_fullscreen = false;
static WINDOWPLACEMENT g_savedPlacement{sizeof(WINDOWPLACEMENT)};
static LONG_PTR g_savedStyle = 0;
static bool g_barVisible = true;
static long long g_lastMouseMs = 0;
static bool g_seekDragging = false;
static const int BAR_H = 92;

static void Layout() {
    if (!g_main) return;
    RECT rc;
    GetClientRect(g_main, &rc);
    int w = rc.right, h = rc.bottom;
    int barH = g_barVisible ? BAR_H : 0;
    if (g_video) MoveWindow(g_video, 0, 0, w, std::max(0, h - barH), TRUE);
    int y = h - barH;
    auto mv = [&](HWND c, int x, int cy, int cw, int ch) {
        if (c) MoveWindow(c, x, y + cy, cw, ch, TRUE);
    };
    if (g_seek) mv(g_seek, 8, 4, std::max(50, w - 150), 26);
    if (g_time) mv(g_time, w - 138, 8, 130, 20);
    int x = 8;
    auto btn = [&](HWND c, int cw) { mv(c, x, 36, cw, 30); x += cw + 6; };
    btn(GetDlgItem(g_main, ID_OPEN), 64);
    btn(g_btnPlay, 76);
    btn(GetDlgItem(g_main, ID_BACK), 56);
    btn(GetDlgItem(g_main, ID_FWD), 56);
    btn(GetDlgItem(g_main, ID_FULL), 76);
    btn(g_btnMute, 170);
    btn(g_btnChromeWin, 170);
    btn(g_btnCaption, 150);
    if (g_vol) mv(g_vol, x, 38, 110, 26);
    if (g_status) mv(g_status, 8, 70, std::max(50, w - 16), 20);
    // show/hide bar controls
    int ids[] = {ID_OPEN, ID_PLAY, ID_BACK, ID_FWD, ID_FULL, ID_CHROME_MUTE, ID_CHROME_WIN, ID_CAPTION_SETTINGS, ID_SEEK, ID_VOL, ID_STATUS, ID_TIME};
    for (int id : ids) {
        HWND c = GetDlgItem(g_main, id);
        if (c) ShowWindow(c, g_barVisible ? SW_SHOW : SW_HIDE);
    }
}

static void SetFullscreen(bool on) {
    if (on == g_fullscreen || !g_main) return;
    if (on) {
        g_savedPlacement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(g_main, &g_savedPlacement);
        g_savedStyle = GetWindowLongPtrW(g_main, GWL_STYLE);
        HMONITOR mon = MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(mon, &mi);
        SetWindowLongPtrW(g_main, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(g_main, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
        g_fullscreen = true;
        g_barVisible = true;
        g_lastMouseMs = NowMs();
    } else {
        SetWindowLongPtrW(g_main, GWL_STYLE, g_savedStyle);
        SetWindowPlacement(g_main, &g_savedPlacement);
        SetWindowPos(g_main, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        g_fullscreen = false;
        g_barVisible = true;
    }
    Layout();
}

static void OpenDialog() {
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = L"영상 파일\0*.mp4;*.mkv;*.avi;*.mpg;*.mpeg;*.ts;*.wmv;*.mov;*.webm;*.m4v;*.flv\0모든 파일\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) LoadFile(file);
}

static void UpdateChromeWinButton() {
    int mode;
    { std::lock_guard<std::mutex> lk(g_st.mu); mode = g_st.chromeWindowMode; }
    const wchar_t* labels[] = {L"크롬 창: 표시 (H)", L"크롬 창: 최소화 (H)", L"크롬 창: 숨김 (H)"};
    if (g_btnChromeWin) SetWindowTextW(g_btnChromeWin, labels[mode]);
}

static void CycleChromeWindow() {
    {
        std::lock_guard<std::mutex> lk(g_st.mu);
        g_st.chromeWindowMode = (g_st.chromeWindowMode + 1) % 3;
    }
    ApplyChromeWindowMode();
    UpdateChromeWinButton();
}

static void ToggleChromeMute() {
    bool muted;
    {
        std::lock_guard<std::mutex> lk(g_st.mu);
        g_st.chromeMuted = !g_st.chromeMuted;
        muted = g_st.chromeMuted;
    }
    if (g_btnMute) SendMessageW(g_btnMute, BM_SETCHECK, muted ? BST_CHECKED : BST_UNCHECKED, 0);
    ApplyVolume();
}

static void OpenCaptionSettingsUi() {
    if (g_captionOpening.exchange(true)) return;
    // Make sure the Chrome window is visible so the user sees the page.
    { std::lock_guard<std::mutex> lk(g_st.mu); g_st.chromeWindowMode = 0; }
    ApplyChromeWindowMode();
    UpdateChromeWinButton();
    if (g_btnCaption) {
        SetWindowTextW(g_btnCaption, L"자막 설정 여는 중…");
        EnableWindow(g_btnCaption, FALSE);
    }
    std::thread([]() {
        bool ok = OpenCaptionSettings();
        if (g_main) PostMessageW(g_main, WM_APP + 2, ok ? 1 : 0, 0);
    }).detach();
}

static void RefreshUi() {
    double pos = g_mpv.GetDouble("time-pos", 0);
    double dur = g_mpv.GetDouble("duration", 0);
    bool paused = g_mpv.GetFlag("pause", false);
    if (g_btnPlay) SetWindowTextW(g_btnPlay, paused ? L"재생" : L"일시정지");
    if (g_time) {
        std::string t = FmtTime(pos) + " / " + FmtTime(dur);
        SetWindowTextW(g_time, Utf8ToWide(t).c_str());
    }
    if (g_seek && !g_seekDragging && dur > 0) {
        SendMessageW(g_seek, TBM_SETPOS, TRUE, (LPARAM)(pos / dur * 1000.0));
    }
    if (g_status) {
        bool hasFile, connected, chromePaused, chromeMuted;
        double chromePos; int corrections;
        {
            std::lock_guard<std::mutex> lk(g_st.mu);
            hasFile = g_st.hasFile; connected = g_st.chromeConnected;
            chromePos = g_st.chromePos; chromePaused = g_st.chromePaused;
            chromeMuted = g_st.chromeMuted; corrections = g_st.corrections;
        }
        std::wstring s;
        if (!hasFile) {
            s = L"파일을 열어주세요 (열기 버튼 / 드래그&드롭). 크롬 음성 창이 자막을 듣습니다.";
        } else {
            char b[256];
            snprintf(b, sizeof b, "영상 %.1f초 / 크롬 음성 %.1f초 / 차이 %+.2f초 / 보정 %d회",
                     pos, chromePos, chromePos - pos, corrections);
            s = Utf8ToWide(b);
            s += connected ? (chromePaused ? L" / 크롬 일시정지" : L" / 크롬 재생 중") : L" / 크롬 연결 안 됨";
            s += chromeMuted ? L" / 크롬 음소거(시험) + 네이티브 소리" : L" / 크롬 소리 + 네이티브 음소거";
            std::string cerr;
            { std::lock_guard<std::mutex> lk(g_st.mu); cerr = g_st.chromeErr; }
            if (!cerr.empty()) s += L" / " + Utf8ToWide(cerr);
        }
        SetWindowTextW(g_status, s.c_str());
    }
}

// Forward mouse activity over the video area to the main window
// (fullscreen bar show/hide, wheel volume). Clicks never pause.
static WNDPROC g_videoOrigProc = nullptr;
static LRESULT CALLBACK VideoProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MOUSEMOVE || msg == WM_MOUSEWHEEL) {
        return SendMessageW(GetParent(hwnd), msg, wp, lp);
    }
    if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) {
        SetFocus(GetParent(hwnd));
        return 0;
    }
    return CallWindowProcW(g_videoOrigProc, hwnd, msg, wp, lp);
}

static LRESULT CALLBACK MainProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_main = hwnd;
        HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);
        g_video = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_BLACKRECT,
                                  0, 0, 100, 100, hwnd, nullptr, inst, nullptr);
        g_videoOrigProc = (WNDPROC)SetWindowLongPtrW(g_video, GWLP_WNDPROC, (LONG_PTR)VideoProc);
        auto mkBtn = [&](int id, const wchar_t* text, DWORD style = BS_PUSHBUTTON) {
            return CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | style,
                                   0, 0, 10, 10, hwnd, (HMENU)(intptr_t)id, inst, nullptr);
        };
        mkBtn(ID_OPEN, L"열기");
        g_btnPlay = mkBtn(ID_PLAY, L"재생");
        mkBtn(ID_BACK, L"-10초");
        mkBtn(ID_FWD, L"+10초");
        mkBtn(ID_FULL, L"전체화면");
        g_btnMute = mkBtn(ID_CHROME_MUTE, L"크롬 음소거 테스트 (M)", BS_AUTOCHECKBOX);
        g_btnChromeWin = mkBtn(ID_CHROME_WIN, L"크롬 창: 표시 (H)");
        g_btnCaption = mkBtn(ID_CAPTION_SETTINGS, L"자막 설정 열기 (C)");
        g_seek = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ,
                                 0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_SEEK, inst, nullptr);
        SendMessageW(g_seek, TBM_SETRANGE, TRUE, MAKELPARAM(0, 1000));
        g_vol = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ,
                                0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_VOL, inst, nullptr);
        SendMessageW(g_vol, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        SendMessageW(g_vol, TBM_SETPOS, TRUE, 80);
        g_time = CreateWindowExW(0, L"STATIC", L"0:00 / 0:00", WS_CHILD | WS_VISIBLE,
                                 0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_TIME, inst, nullptr);
        g_status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
                                   0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_STATUS, inst, nullptr);
        HFONT font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                                 DEFAULT_PITCH, L"Malgun Gothic");
        EnumChildWindows(hwnd, [](HWND c, LPARAM f) -> BOOL {
            SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
            return TRUE;
        }, (LPARAM)font);
        DragAcceptFiles(hwnd, TRUE);
        SetTimer(hwnd, 1, 500, nullptr);
        Layout();
        return 0;
    }
    case WM_SIZE:
        Layout();
        return 0;
    case WM_TIMER:
        SyncTick();
        RefreshUi();
        if (g_fullscreen && g_barVisible && !g_mpv.GetFlag("pause", false) &&
            NowMs() - g_lastMouseMs > 2500) {
            POINT pt; GetCursorPos(&pt);
            RECT rc; GetWindowRect(hwnd, &rc);
            // keep bar if mouse is over the bar area
            if (pt.y < rc.bottom - BAR_H) {
                g_barVisible = false;
                Layout();
            }
        }
        return 0;
    case WM_MOUSEMOVE:
        g_lastMouseMs = NowMs();
        if (g_fullscreen && !g_barVisible) { g_barVisible = true; Layout(); }
        return 0;
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        std::lock_guard<std::mutex> lk(g_st.mu);
        g_st.volume = std::clamp(g_st.volume + (delta > 0 ? 0.05 : -0.05), 0.0, 1.0);
        double v = g_st.volume;
        if (g_vol) SendMessageW(g_vol, TBM_SETPOS, TRUE, (LPARAM)(v * 100));
        // ApplyVolume takes the lock itself; do it after releasing
        // (lock_guard scope ends at case end, so post a message instead)
        PostMessageW(hwnd, WM_APP + 1, 0, 0);
        return 0;
    }
    case WM_APP + 1:
        ApplyVolume();
        return 0;
    case WM_APP + 2: {
        g_captionOpening = false;
        if (g_btnCaption) {
            SetWindowTextW(g_btnCaption, L"자막 설정 열기 (C)");
            EnableWindow(g_btnCaption, TRUE);
        }
        if (!wp) {
            MessageBoxW(hwnd,
                        L"자막 설정 페이지를 열지 못했습니다.\n"
                        L"크롬 음성 창이 떠 있는지 확인하고 다시 눌러주세요.",
                        L"testplayer", MB_OK | MB_ICONWARNING);
        }
        return 0;
    }
    case WM_HSCROLL: {
        HWND ctl = (HWND)lp;
        if (ctl == g_seek) {
            int code = LOWORD(wp);
            if (code == TB_THUMBTRACK) g_seekDragging = true;
            if (code == TB_ENDTRACK || code == TB_THUMBPOSITION) {
                g_seekDragging = false;
                double dur = g_mpv.GetDouble("duration", 0);
                LRESULT p = SendMessageW(g_seek, TBM_GETPOS, 0, 0);
                if (dur > 0) SeekTo(dur * (double)p / 1000.0);
                SetFocus(hwnd);
            }
        } else if (ctl == g_vol) {
            LRESULT p = SendMessageW(g_vol, TBM_GETPOS, 0, 0);
            { std::lock_guard<std::mutex> lk(g_st.mu); g_st.volume = (double)p / 100.0; }
            ApplyVolume();
            if (LOWORD(wp) == TB_ENDTRACK) SetFocus(hwnd);
        }
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp);
        switch (id) {
        case ID_OPEN: OpenDialog(); break;
        case ID_PLAY: TogglePlay(); break;
        case ID_BACK: SeekRel(-10); break;
        case ID_FWD: SeekRel(10); break;
        case ID_FULL: SetFullscreen(!g_fullscreen); break;
        case ID_CHROME_MUTE: ToggleChromeMute(); break;
        case ID_CHROME_WIN: CycleChromeWindow(); break;
        case ID_CAPTION_SETTINGS: OpenCaptionSettingsUi(); break;
        }
        SetFocus(hwnd);  // keep space/arrows for playback, not button re-trigger
        return 0;
    }
    case WM_KEYDOWN: {
        switch (wp) {
        case VK_SPACE: TogglePlay(); return 0;
        case VK_LEFT: SeekRel(-10); return 0;
        case VK_RIGHT: SeekRel(10); return 0;
        case VK_RETURN:
        case 'F': SetFullscreen(!g_fullscreen); return 0;
        case VK_ESCAPE: if (g_fullscreen) SetFullscreen(false); return 0;
        case 'M': ToggleChromeMute(); return 0;
        case 'H': CycleChromeWindow(); return 0;
        case 'C': OpenCaptionSettingsUi(); return 0;
        case 'O': OpenDialog(); return 0;
        }
        return 0;
    }
    case WM_DROPFILES: {
        HDROP drop = (HDROP)wp;
        wchar_t path[MAX_PATH];
        if (DragQueryFileW(drop, 0, path, MAX_PATH)) LoadFile(path);
        DragFinish(drop);
        return 0;
    }
    case WM_DESTROY: {
        g_running = false;
        HWND chrome = FindChromeWindow();
        if (chrome) PostMessageW(chrome, WM_CLOSE, 0, 0);
        BroadcastCmd("{\"cmd\":\"pause\"}");
        g_mpv.Shutdown();
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------- selftest (no GUI; verifies mpv, server, audio stream, sync state) ----------
static std::string HttpRequest(const std::string& req, size_t maxRead, bool readAll) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return "";
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)g_port);
    DWORD timeout = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof timeout);
    if (connect(s, (sockaddr*)&addr, sizeof addr) != 0) { closesocket(s); return ""; }
    SendAll(s, req);
    std::string out;
    char buf[16384];
    while (out.size() < maxRead) {
        int n = recv(s, buf, (int)std::min(sizeof buf, maxRead - out.size()), 0);
        if (n <= 0) break;
        out.append(buf, (size_t)n);
        if (!readAll && out.size() >= maxRead) break;
    }
    closesocket(s);
    return out;
}

static int RunSelfTest(const std::wstring& file) {
    std::string log;
    auto check = [&](const char* name, bool ok, const std::string& detail = "") {
        log += std::string(ok ? "PASS " : "FAIL ") + name + (detail.empty() ? "" : " - " + detail) + "\n";
        return ok;
    };
    bool all = true;
    std::wstring err;
    all &= check("libmpv load", g_mpv.LoadDll(err), WideToUtf8(err));
    if (!g_mpv.dll) { /* still write log below */ }
    else {
        all &= check("mpv init (vo=null)", g_mpv.Init(nullptr, true, err), WideToUtf8(err));
    }
    bool serverOk = StartServer();
    all &= check("http server start", serverOk, "port=" + std::to_string(g_port));

    if (g_mpv.h && !file.empty()) {
        LoadFile(file);
        double dur = 0;
        for (int i = 0; i < 50 && dur <= 0; i++) {
            Sleep(200);
            dur = g_mpv.GetDouble("duration", 0);
            SyncTick();
        }
        char b[128];
        snprintf(b, sizeof b, "duration=%.2f", dur);
        all &= check("mpv loadfile + duration", dur > 0, b);
        // simulate chrome audio page reporting playback -> handshake should start mpv
        {
            std::lock_guard<std::mutex> lk(g_st.mu);
            g_st.chromeConnected = true;
            g_st.chromePaused = false;
            g_st.chromePos = 0.5;
            g_st.chromeReportMs = NowMs();
        }
        SyncTick();
        all &= check("sync handshake starts mpv", !g_mpv.GetFlag("pause", true));
        SeekTo(2.0);
        Sleep(700);
        double pos = g_mpv.GetDouble("time-pos", 0);
        snprintf(b, sizeof b, "pos=%.2f", pos);
        all &= check("mpv seek", pos > 1.0, b);
    }

    // audio page
    {
        std::string r = HttpRequest("GET /audio-page?token=" + g_token + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", 65536, true);
        all &= check("audio page 200 + title", r.find("200") != std::string::npos && r.find("TestPlayer") != std::string::npos);
        all &= check("audio page diagnostics", r.find("readyState") != std::string::npos && r.find("playErr") != std::string::npos);
        std::string r403 = HttpRequest("GET /audio-page?token=wrong HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", 4096, true);
        all &= check("bad token rejected", r403.find("403") != std::string::npos);
    }
    // report + state roundtrip
    {
        std::string body = "{\"pos\":3.25,\"paused\":false,\"loaded\":true}";
        std::string req = "POST /report?token=" + g_token + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: " +
                          std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        HttpRequest(req, 4096, true);
        std::string st = HttpRequest("GET /state?token=" + g_token + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", 8192, true);
        all &= check("report/state roundtrip", st.find("\"chromePos\":3.250") != std::string::npos, st.substr(st.find("\r\n\r\n") + 4));
    }
    // audio stream bytes (MP3 frame sync or ID3)
    if (!file.empty()) {
        std::string r = HttpRequest("GET /audio?token=" + g_token + "&start=0 HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", 262144, false);
        size_t he = r.find("\r\n\r\n");
        bool ok = false;
        std::string detail;
        if (he != std::string::npos && r.size() > he + 100) {
            const unsigned char* p = (const unsigned char*)r.data() + he + 4;
            ok = (p[0] == 'I' && p[1] == 'D' && p[2] == '3') || (p[0] == 0xFF && (p[1] & 0xE0) == 0xE0);
            char b[128];
            snprintf(b, sizeof b, "bytes=%zu first=%02x %02x %02x", r.size() - he - 4, p[0], p[1], p[2]);
            detail = b;
        }
        all &= check("audio stream mp3 (ffmpeg loudnorm)", ok, detail);
    }

    log += all ? "SELFTEST OK\n" : "SELFTEST FAILED\n";
    // write log next to exe and to D:\tmp if present
    for (const std::wstring& p : {ExeDir() + L"\\selftest.log", std::wstring(L"D:\\tmp\\testplayer_selftest.log")}) {
        HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            WriteFile(f, log.data(), (DWORD)log.size(), &w, nullptr);
            CloseHandle(f);
        }
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        DWORD w = 0;
        WriteConsoleA(GetStdHandle(STD_OUTPUT_HANDLE), log.c_str(), (DWORD)log.size(), &w, nullptr);
    }
    g_running = false;
    g_mpv.Shutdown();
    return all ? 0 : 1;
}

// ---------- entry ----------
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR cmdLine, int showCmd) {
    std::wstring cmd = cmdLine ? cmdLine : L"";
    if (cmd.find(L"--register") != std::wstring::npos ||
        cmd.find(L"--unregister") != std::wstring::npos) {
        return 0;  // no-op: never register system settings on install/first run
    }
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 2 && std::wstring(argv[1]) == L"--selftest") {
        std::wstring file = argc >= 3 ? argv[2] : L"";
        return RunSelfTest(file);
    }
    std::wstring startFile;
    if (argc >= 2 && argv[1][0] != L'-') startFile = argv[1];

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);

    WNDCLASSW wc{};
    wc.lpfnWndProc = MainProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"TestPlayerMain";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, L"TestPlayerMain", L"testplayer",
                                WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1100, 720,
                                nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;
    ShowWindow(hwnd, showCmd);
    UpdateWindow(hwnd);

    std::wstring err;
    if (!g_mpv.LoadDll(err) || !g_mpv.Init(g_video, false, err)) {
        MessageBoxW(hwnd, err.c_str(), L"testplayer", MB_OK | MB_ICONERROR);
        return 1;
    }
    if (!StartServer()) {
        MessageBoxW(hwnd, L"로컬 서버 시작 실패", L"testplayer", MB_OK | MB_ICONERROR);
        return 1;
    }
    std::wstring chromeErr;
    if (!LaunchChrome(chromeErr)) {
        MessageBoxW(hwnd, (chromeErr + L"\n영상은 재생되지만 실시간 자막은 받을 수 없습니다.").c_str(),
                    L"testplayer", MB_OK | MB_ICONWARNING);
    }
    ApplyVolume();
    if (!startFile.empty()) LoadFile(startFile);
    SetFocus(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}
