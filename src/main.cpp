// EasyPlayer v2: native video (libmpv) + audio-only Chrome live caption.
// Video plays natively (no transcoding: HEVC/HDR/image subtitles work);
// only the audio is sent to a hidden Chrome window whose Live Caption /
// Live Translate bubble shows the translated captions. See GEMINI.md.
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
#include <winhttp.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "../../common/AiOpenUpdater.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "winhttp.lib")

static const wchar_t* kAppVersion = L"2.0.4";
static const wchar_t* kAppName = L"EasyPlayer";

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
static std::wstring AppDataDir() {
    wchar_t local[MAX_PATH] = {};
    SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local);
    return std::wstring(local) + L"\\EasyPlayer";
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
    std::string out;
    for (size_t i = p + 1; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) { out += s[++i]; continue; }
        if (s[i] == '"') break;
        out += s[i];
    }
    return out;
}
static std::string JsonEscape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (c == '\n') o += "\\n";
        else if ((unsigned char)c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += c;
    }
    return o;
}
// Parse a JSON array of strings (for the single-instance /open route).
static std::vector<std::wstring> JsonStringArray(const std::string& s) {
    std::vector<std::wstring> out;
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '"') { i++; continue; }
        std::string cur;
        i++;
        bool closed = false;
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') { closed = true; break; }
            if (c == '\\' && i < s.size()) {
                char e = s[i++];
                if (e == 'n') cur += '\n';
                else if (e == 't') cur += '\t';
                else if (e == 'r') cur += '\r';
                else if (e == 'u' && i + 4 <= s.size()) {
                    unsigned cp = (unsigned)strtoul(s.substr(i, 4).c_str(), nullptr, 16);
                    i += 4;
                    wchar_t wch = (wchar_t)cp;
                    cur += WideToUtf8(std::wstring(1, wch));
                } else cur += e;
            } else cur += c;
        }
        if (closed && !cur.empty()) out.push_back(Utf8ToWide(cur));
    }
    return out;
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
static std::wstring BaseName(const std::wstring& path) {
    size_t p = path.find_last_of(L"\\/");
    return p == std::wstring::npos ? path : path.substr(p + 1);
}
static std::wstring DirName(const std::wstring& path) {
    size_t p = path.find_last_of(L"\\/");
    return p == std::wstring::npos ? L"." : path.substr(0, p);
}
static std::wstring StemName(const std::wstring& path) {
    std::wstring b = BaseName(path);
    size_t p = b.find_last_of(L'.');
    return p == std::wstring::npos ? b : b.substr(0, p);
}
static std::wstring LowerW(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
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
typedef char* (*PFN_mpv_get_property_string)(mpv_handle*, const char*);
typedef void (*PFN_mpv_free)(void*);
typedef int (*PFN_mpv_command)(mpv_handle*, const char**);
typedef mpv_event* (*PFN_mpv_wait_event)(mpv_handle*, double);
typedef void (*PFN_mpv_terminate_destroy)(mpv_handle*);
typedef const char* (*PFN_mpv_error_string)(int);
enum { MPV_FORMAT_FLAG = 3, MPV_FORMAT_DOUBLE = 5 };

struct Mpv {
    HMODULE dll = nullptr;
    mpv_handle* h = nullptr;
    PFN_mpv_create create = nullptr;
    PFN_mpv_initialize initialize = nullptr;
    PFN_mpv_set_option_string set_option = nullptr;
    PFN_mpv_set_property_string set_prop = nullptr;
    PFN_mpv_get_property get_prop = nullptr;
    PFN_mpv_get_property_string get_prop_string = nullptr;
    PFN_mpv_free mpv_free_fn = nullptr;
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
        get_prop_string = (PFN_mpv_get_property_string)get("mpv_get_property_string");
        mpv_free_fn = (PFN_mpv_free)get("mpv_free");
        command = (PFN_mpv_command)get("mpv_command");
        wait_event = (PFN_mpv_wait_event)get("mpv_wait_event");
        destroy = (PFN_mpv_terminate_destroy)get("mpv_terminate_destroy");
        error_string = (PFN_mpv_error_string)get("mpv_error_string");
        if (!create || !initialize || !set_option || !set_prop || !get_prop ||
            !get_prop_string || !mpv_free_fn || !command || !wait_event || !destroy) {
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
        // External subtitles in the same folder are handled by us
        // (CC toggle decides), not by mpv's own auto-loading.
        set_option(h, "sub-auto", "no");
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
    std::string GetString(const std::string& name) {
        if (!h) return "";
        char* s = get_prop_string(h, name.c_str());
        if (!s) return "";
        std::string out = s;
        mpv_free_fn(s);
        return out;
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

// ---------- settings (persisted) ----------
struct Settings {
    double volume = 0.8;
    bool muted = false;
    int skipSec = 10;          // 5 / 10 / 30
    bool captionOn = true;     // Chrome live caption on/off (main-bar toggle)
    int soundOutput = 0;       // 0 chrome audible, 1 native audible (chrome muted)
    bool ccOn = true;
    int fileAssoc = -1;        // -1 never chosen, 0 off, 1 on
};
static Settings g_set;
static std::wstring g_settingsPathOverride;  // selftest only
static std::wstring SettingsPath() {
    return g_settingsPathOverride.empty() ? AppDataDir() + L"\\settings.ini"
                                          : g_settingsPathOverride;
}
static void LoadSettings() {
    HANDLE f = CreateFileW(SettingsPath().c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char buf[4096] = {};
    DWORD got = 0;
    ReadFile(f, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(f);
    std::string s(buf, got);
    auto getD = [&](const char* k, double def) {
        std::string key = std::string(k) + "=";
        size_t p = s.find(key);
        return p == std::string::npos ? def : strtod(s.c_str() + p + key.size(), nullptr);
    };
    auto getI = [&](const char* k, int def) { return (int)getD(k, def); };
    g_set.volume = std::clamp(getD("volume", 0.8), 0.0, 1.0);
    g_set.muted = getI("muted", 0) != 0;
    g_set.skipSec = getI("skipSec", 10);
    if (g_set.skipSec != 5 && g_set.skipSec != 10 && g_set.skipSec != 30) g_set.skipSec = 10;
    g_set.captionOn = getI("captionOn", 1) != 0;
    g_set.soundOutput = std::clamp(getI("soundOutput", 0), 0, 1);
    g_set.ccOn = getI("ccOn", 1) != 0;
    g_set.fileAssoc = getI("fileAssoc", -1);
}
static void SaveSettings() {
    SHCreateDirectoryExW(nullptr, AppDataDir().c_str(), nullptr);
    char buf[512];
    snprintf(buf, sizeof buf,
             "volume=%.3f\nmuted=%d\nskipSec=%d\ncaptionOn=%d\n"
             "soundOutput=%d\nccOn=%d\nfileAssoc=%d\n",
             g_set.volume, g_set.muted ? 1 : 0, g_set.skipSec,
             g_set.captionOn ? 1 : 0, g_set.soundOutput, g_set.ccOn ? 1 : 0,
             g_set.fileAssoc);
    HANDLE f = CreateFileW(SettingsPath().c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(f, buf, (DWORD)strlen(buf), &w, nullptr);
        CloseHandle(f);
    }
}

// ---------- shared state ----------
struct Track {
    int id = -1;        // mpv track id (aid/sid value)
    int ffIndex = -1;   // ffmpeg stream index (for chrome audio mapping)
    std::string type;   // audio / sub / video
    std::string lang;
    std::string title;
    std::string codec;
    bool selected = false;
    bool external = false;
};
struct State {
    std::mutex mu;
    std::wstring file;
    bool hasFile = false;
    bool chromeConnected = false;
    double chromePos = 0;
    bool chromePaused = true;
    long long chromeReportMs = 0;
    std::string chromeErr;
    std::string chromeVis;  // document.visibilityState reported by audio page
    int corrections = 0;
    int audioFfIndex = -1;  // ffmpeg stream for chrome audio; -1 = default audio
};
static State g_st;
static std::string g_token;
static int g_port = 0;
static std::atomic<bool> g_running{true};
static bool g_selfTest = false;
static HWND g_main = nullptr;
static HWND g_video = nullptr;
static std::vector<std::wstring> g_playlist;
static int g_playIndex = -1;
static std::vector<Track> g_tracks;
static double g_rate = 1.0;
static bool g_pendingSubApply = false;
static long long g_pendingSubMs = 0;
static bool g_externalSubAdded = false;
static int g_fileGen = 0;
static bool g_eofHandled = false;

static bool ChromeMuted() { return g_set.soundOutput == 1; }
extern std::atomic<bool> g_pendingStart;  // defined in playback/sync section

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
<title>EasyPlayer 음성</title>
<style>
body{font-family:'Malgun Gothic',sans-serif;background:#1b1e24;color:#e8ecf1;margin:0;padding:20px}
h1{font-size:18px;margin:0 0 6px}
p{color:#9fb0c3;font-size:13px;line-height:1.6}
#status{font-size:15px;background:#242a33;border:1px solid #39424f;border-radius:8px;padding:14px;margin-top:14px;white-space:pre-line}
</style></head><body>
<h1>EasyPlayer 음성 (자막용)</h1>
<p>이 창에서 재생되는 소리를 크롬 실시간 자막이 듣습니다. 평소에는 이 창이 숨겨져 있고
자막 버블만 화면에 뜹니다. 이 창은 닫지 마세요.</p>
<div id="status">연결 중…</div>
<audio id="au" preload="auto"></audio>
<script>
const token = new URLSearchParams(location.search).get('token') || '';
const au = document.getElementById('au');
const statusEl = document.getElementById('status');
let offset = 0, wantPlay = false, rate = 1, vol = 0.8, muted = false, loaded = false, playErr = '';
function tryPlay(){ const pr = au.play(); if (pr) pr.then(()=>{ playErr=''; }).catch(e=>{ if (e.name !== 'AbortError') playErr = '재생 시작 실패: ' + e.name; }); }
au.addEventListener('playing', () => { playErr=''; });
au.addEventListener('canplay', () => { if (wantPlay && au.paused) tryPlay(); });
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
  if (wantPlay && loaded && au.paused && au.readyState >= 2) tryPlay();
  const pos = loaded ? offset + (au.currentTime || 0) : 0;
  statusEl.textContent =
    '상태: ' + (!loaded ? '파일 대기 중' : (au.paused ? '일시정지' : '재생 중')) + '\n' +
    '음성 위치: ' + pos.toFixed(1) + '초\n' +
    '음소거: ' + (muted ? '켜짐' : '꺼짐') + ' / 볼륨 ' + Math.round(vol * 100) + '%\n' +
    '오디오 상태: readyState=' + au.readyState + ' networkState=' + au.networkState +
    (au.error ? ' 오류코드=' + au.error.code : '') + (playErr ? '\n' + playErr : '');
  fetch('/report?token=' + encodeURIComponent(token), {
    method: 'POST', headers: {'Content-Type': 'application/json'},
    body: JSON.stringify({pos: pos, paused: au.paused, loaded: loaded, err: playErr, vis: document.visibilityState})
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
// Loudness normalization is always applied: quiet sources (-37 LUFS class)
// are not recognized by Live Caption at all (measured 2026-12-20).
static void ServeAudio(SOCKET s, double start) {
    std::wstring file;
    int ffIndex;
    {
        std::lock_guard<std::mutex> lk(g_st.mu);
        file = g_st.file;
        ffIndex = g_st.audioFfIndex;
    }
    if (file.empty()) {
        SendAll(s, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    std::wstring ffmpeg = ExeDir() + L"\\ffmpeg.exe";
    if (!FileExists(ffmpeg)) ffmpeg = L"ffmpeg.exe";
    wchar_t startBuf[64];
    swprintf(startBuf, 64, L"%.3f", start);
    std::wstring cmd = L"\"" + ffmpeg + L"\" -hide_banner -loglevel error -nostdin -ss " + startBuf +
        L" -i \"" + file + L"\" -vn";
    if (ffIndex >= 0) cmd += L" -map 0:" + std::to_wstring(ffIndex);
    cmd += L" -af loudnorm=I=-16:TP=-1.5:LRA=11 -ac 2 -ar 48000"
           L" -c:a libmp3lame -b:a 192k -f mp3 -";
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        SendAll(s, "HTTP/1.1 500 Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = nul;
    si.hStdInput = nul;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        CloseHandle(rd);
        SendAll(s, "HTTP/1.1 500 Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    SendAll(s, "HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n");
    char buf[65536];
    DWORD got = 0;
    while (ReadFile(rd, buf, sizeof buf, &got, nullptr) && got > 0) {
        if (!SendAll(s, buf, got)) break;
    }
    CloseHandle(rd);
    TerminateProcess(pi.hProcess, 0);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

#define WM_APP_VOLUME (WM_APP + 1)
#define WM_APP_CAPTION_DONE (WM_APP + 2)
#define WM_APP_OPEN_FILES (WM_APP + 3)
#define WM_APP_CONTEXT (WM_APP + 4)
#define WM_APP_UPDATE (WM_APP + 5)
#define WM_APP_REAPPLY_CHROME (WM_APP + 6)
#define WM_APP_CAPTION_TOGGLE_DONE (WM_APP + 7)

static void HandleConn(SOCKET s) {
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
    auto reply = [&](const std::string& payload, const char* ctype = "application/json") {
        char h[256];
        snprintf(h, sizeof h, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                 ctype, payload.size());
        SendAll(s, h);
        SendAll(s, payload);
        closesocket(s);
    };
    // Selftest-only fake update manifest/setup (no token; never in GUI mode).
    if (g_selfTest && route == "/fake-versions.json") {
        std::string ver = GetQueryParam(path, "v");
        if (ver.empty()) ver = "9.9.9";
        char j[1024];
        snprintf(j, sizeof j,
                 "{\"programs\":{\"easyplayer\":{\"version\":\"%s\","
                 "\"setup_url\":\"http://127.0.0.1:%d/fake-setup\","
                 "\"setup_sha256\":\"%s\",\"setup_size\":4}}}",
                 ver.c_str(), g_port,
                 "0000000000000000000000000000000000000000000000000000000000000000");
        reply(j);
        return;
    }
    if (g_selfTest && route == "/fake-setup") {
        reply("FAKE", "application/octet-stream");
        return;
    }
    bool authed = GetQueryParam(path, "token") == g_token;
    if (!authed) {
        SendAll(s, "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        closesocket(s);
        return;
    }
    if (route == "/" || route == "/audio-page") {
        reply(AudioPageHtml(), "text/html; charset=utf-8");
    } else if (route == "/events") {
        SendAll(s, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\nConnection: keep-alive\r\n\r\n");
        {
            std::lock_guard<std::mutex> lk(g_sseMu);
            g_sseClients.push_back(s);
            std::lock_guard<std::mutex> lk2(g_st.mu);
            g_st.chromeConnected = true;
        }
        std::wstring file;
        { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; }
        if (!file.empty()) {
            double pos = g_mpv.GetDouble("time-pos", 0);
            bool paused = g_mpv.GetFlag("pause", false) && !g_pendingStart;
            char j[256];
            snprintf(j, sizeof j, "{\"cmd\":\"load\",\"pos\":%.3f,\"playing\":%s,\"volume\":%.3f,\"muted\":%s,\"rate\":%.3f}",
                     pos, paused ? "false" : "true", g_set.muted ? 0.0 : g_set.volume,
                     ChromeMuted() ? "true" : "false", g_rate);
            BroadcastCmd(j);
        }
    } else if (route == "/audio") {
        double start = strtod(GetQueryParam(path, "start").c_str(), nullptr);
        ServeAudio(s, start < 0 ? 0 : start);
        closesocket(s);
    } else if (route == "/report" && method == "POST") {
        {
            std::lock_guard<std::mutex> lk(g_st.mu);
            g_st.chromePos = JsonNum(body, "pos", g_st.chromePos);
            g_st.chromePaused = JsonBool(body, "paused", g_st.chromePaused);
            g_st.chromeReportMs = NowMs();
            g_st.chromeErr = JsonStr(body, "err");
            g_st.chromeVis = JsonStr(body, "vis");
            g_st.chromeConnected = true;
        }
        reply("{}");
    } else if (route == "/open" && method == "POST") {
        // Single instance: a second launch forwards its files here.
        auto* files = new std::vector<std::wstring>(JsonStringArray(body));
        if (g_main && !files->empty()) {
            PostMessageW(g_main, WM_APP_OPEN_FILES, 0, (LPARAM)files);
        } else {
            // selftest: record directly
            g_playlist = *files;
            g_playIndex = files->empty() ? -1 : 0;
            delete files;
        }
        reply("{\"ok\":true}");
    } else if (route == "/state") {
        std::string j;
        {
            std::lock_guard<std::mutex> lk(g_st.mu);
            char b[768];
            snprintf(b, sizeof b,
                     "{\"hasFile\":%s,\"chromeConnected\":%s,\"chromePos\":%.3f,\"chromePaused\":%s,"
                     "\"chromeMuted\":%s,\"volume\":%.3f,\"corrections\":%d,\"mpvPos\":%.3f,\"mpvPaused\":%s,"
                     "\"captionOn\":%s,\"mpvMuted\":%s,"
                     "\"playlist\":%zu,\"playIndex\":%d,\"version\":\"%s\",\"chromeVis\":\"%s\"}",
                     g_st.hasFile ? "true" : "false", g_st.chromeConnected ? "true" : "false",
                     g_st.chromePos, g_st.chromePaused ? "true" : "false",
                     ChromeMuted() ? "true" : "false", g_set.volume, g_st.corrections,
                     g_mpv.GetDouble("time-pos", 0), g_mpv.GetFlag("pause", false) ? "true" : "false",
                     g_set.captionOn ? "true" : "false",
                     g_mpv.GetFlag("mute", false) ? "true" : "false",
                     g_playlist.size(), g_playIndex, WideToUtf8(kAppVersion).c_str(),
                     g_st.chromeVis.c_str());
            j = b;
        }
        reply(j);
    } else {
        SendAll(s, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        closesocket(s);
    }
}

static bool StartServer() {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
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

// ---------- single instance ----------
static std::wstring InstancePath() { return AppDataDir() + L"\\instance.json"; }
static void WriteInstanceFile() {
    SHCreateDirectoryExW(nullptr, AppDataDir().c_str(), nullptr);
    char buf[256];
    // hwnd is for diagnostics/automation (session-0 shells cannot
    // enumerate the GUI desktop's windows to find the main window).
    snprintf(buf, sizeof buf,
             "{\"port\":%d,\"token\":\"%s\",\"pid\":%lu,\"hwnd\":%llu}",
             g_port, g_token.c_str(), GetCurrentProcessId(),
             (unsigned long long)(uintptr_t)g_main);
    HANDLE f = CreateFileW(InstancePath().c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(f, buf, (DWORD)strlen(buf), &w, nullptr);
        CloseHandle(f);
    }
}
static bool ForwardToExistingInstance(const std::vector<std::wstring>& files) {
    HANDLE f = CreateFileW(InstancePath().c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    char buf[512] = {};
    DWORD got = 0;
    ReadFile(f, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(f);
    std::string s(buf, got);
    int port = (int)JsonNum(s, "port", 0);
    std::string token = JsonStr(s, "token");
    if (port <= 0 || token.empty()) return false;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) return false;
    DWORD timeout = 3000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof timeout);
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof timeout);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)port);
    bool ok = false;
    if (connect(sock, (sockaddr*)&addr, sizeof addr) == 0) {
        std::string body = "[";
        for (size_t i = 0; i < files.size(); i++) {
            if (i) body += ",";
            body += "\"" + JsonEscape(WideToUtf8(files[i])) + "\"";
        }
        body += "]";
        std::string req = "POST /open?token=" + token +
            " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        if (SendAll(sock, req)) {
            char rb[1024];
            int n = recv(sock, rb, sizeof rb - 1, 0);
            if (n > 0) {
                rb[n] = 0;
                ok = strstr(rb, " 200 ") != nullptr;
            }
        }
    }
    closesocket(sock);
    return ok;
}

// ---------- Chrome (audio window) ----------
static std::wstring FindChrome() {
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
    return AppDataDir() + L"\\ChromeProfile";
}
// Seed live caption/translate preferences only when the profile is first
// created. The existing EasyPlayer profile (with the user's caption
// settings and language packs) is reused as-is and never overwritten.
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
// Chrome audio window handling.
// Live Caption does not attach while the Chrome window has never been
// visible (v2.0.0: SW_HIDE from launch -> audio plays, no bubble until
// caption settings showed the window once). v2.0.1 showed the window
// until first playback, which looked like an error flashing on screen
// (user report). v2.0.2 keeps the window "visible" to Chrome but
// invisible to the user: a layered window with alpha 0, tool-window
// (no taskbar/Alt-Tab), click-through and topmost, at normal on-screen
// coordinates. Measured 2026-12-20 with a temp profile:
//  - on-screen window ghosted this way: visibilityState stays "visible"
//  - window launched off-screen (-10000,-10000): visibilityState stays
//    "hidden" even after moving it on-screen / activating it, so the
//    window must be created on-screen and ghosted immediately
//  - DwmSetWindowAttribute(DWMWA_CLOAK) on Chrome's window returns
//    E_ACCESSDENIED (other process), so cloaking is not available
//  - SetParent embedding was rejected: clipped child risks occlusion
//    "hidden" and Chrome fights reparenting (focus/resize/DPI)
static std::atomic<DWORD> g_chromePid{0};
static std::atomic<HWND> g_chromeHwnd{nullptr};
static std::atomic<bool> g_captionSettingsOpen{false};

static bool LaunchChrome(std::wstring& err) {
    std::wstring chrome = FindChrome();
    if (chrome.empty()) { err = L"Google Chrome을 찾을 수 없음"; return false; }
    SeedChromeProfile();
    char url[256];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/audio-page?token=%s", g_port, g_token.c_str());
    // When the window will be ghost-hidden, create it tiny at the corner
    // so nothing visible flashes before the ghost attributes land; it is
    // resized to normal size (still alpha 0) right after. It must still
    // be created on-screen or Chrome keeps the page "hidden" forever.
    bool ghost = !g_captionSettingsOpen;  // always ghost; no show/hide toggle
    std::wstring cmd = L"\"" + chrome + L"\" --app=" + Utf8ToWide(url) +
        L" --user-data-dir=\"" + ChromeProfileDir() + L"\"" +
        L" --remote-debugging-port=0"
        L" --autoplay-policy=no-user-gesture-required"
        L" --no-first-run --no-default-browser-check" +
        (ghost ? L" --window-size=1,1 --window-position=0,0"
               : L" --window-size=560,420 --window-position=80,80");
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        err = L"Chrome 실행 실패";
        return false;
    }
    g_chromePid = pi.dwProcessId;
    g_chromeHwnd = nullptr;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
static bool IsChromeWidget(HWND hwnd) {
    // Exact match: Chrome_WidgetWin_0 is a hidden helper window of the
    // same process; ghosting that one leaves the real window visible
    // (measured 2026-12-20). The browser window is Chrome_WidgetWin_1.
    wchar_t cls[128];
    GetClassNameW(hwnd, cls, 128);
    return wcscmp(cls, L"Chrome_WidgetWin_1") == 0;
}
static HWND FindChromeWindow() {
    HWND cached = g_chromeHwnd.load();
    if (cached && IsWindow(cached) && IsChromeWidget(cached)) return cached;
    struct Ctx { HWND found = nullptr; };
    Ctx ctx;
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = (Ctx*)lp;
        if (hwnd == g_main) return TRUE;
        wchar_t title[256];
        GetWindowTextW(hwnd, title, 256);
        if (wcsstr(title, L"EasyPlayer 음성") && IsChromeWidget(hwnd)) {
            c->found = hwnd;
            return FALSE;
        }
        return TRUE;
    }, (LPARAM)&ctx);
    if (ctx.found) g_chromeHwnd = ctx.found;
    return ctx.found;
}
// The window exists before the page title is set; find it by the Chrome
// process id so the ghost attributes land before the first paint.
static HWND FindChromeWindowEarly() {
    HWND w = FindChromeWindow();
    if (w) return w;
    DWORD pid = g_chromePid.load();
    if (!pid) return nullptr;
    struct Ctx { DWORD pid; HWND found = nullptr; };
    Ctx ctx{pid};
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = (Ctx*)lp;
        DWORD wpid = 0;
        GetWindowThreadProcessId(hwnd, &wpid);
        if (wpid != c->pid || !IsChromeWidget(hwnd)) return TRUE;
        if (!(GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_VISIBLE)) return TRUE;
        RECT rc;
        if (!GetWindowRect(hwnd, &rc)) return TRUE;
        if (rc.right - rc.left < 1 || rc.bottom - rc.top < 1) return TRUE;
        c->found = hwnd;
        return FALSE;
    }, (LPARAM)&ctx);
    if (ctx.found) g_chromeHwnd = ctx.found;
    return ctx.found;
}
static void MakeChromeGhost(HWND hwnd) {
    auto applyAttrs = [&]() {
        LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        ex |= WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT;
        ex &= ~WS_EX_APPWINDOW;
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
        SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);
    };
    applyAttrs();
    RECT rc;
    GetWindowRect(hwnd, &rc);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    // Tiny/off-screen creation rect: move to the normal spot (alpha is
    // already 0, so this is not visible). Otherwise keep the user's spot.
    bool tiny = w < 200 || h < 150;
    bool offscreen = rc.right < 0 || rc.bottom < 0;
    SetWindowPos(hwnd, HWND_TOPMOST,
                 (tiny || offscreen) ? 80 : rc.left,
                 (tiny || offscreen) ? 80 : rc.top,
                 tiny ? 560 : w, tiny ? 420 : h,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    // Chrome may reset the extended style when the window is shown;
    // re-apply so tool-window/transparent/alpha stick.
    applyAttrs();
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}
static void MakeChromeNormal(HWND hwnd, bool foreground) {
    // Restore opacity before dropping the layered style, otherwise the
    // window would stay invisible in its normal state.
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    ex &= ~(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
    RECT rc;
    GetWindowRect(hwnd, &rc);
    if (rc.right - rc.left < 200 || rc.bottom - rc.top < 150)
        SetWindowPos(hwnd, HWND_NOTOPMOST, 80, 80, 560, 420,
                     SWP_NOACTIVATE | SWP_FRAMECHANGED);
    else
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    ShowWindow(hwnd, SW_RESTORE);
    if (foreground) SetForegroundWindow(hwnd);
}
// The Chrome window is always ghost-hidden; the only exception is the
// caption settings page the user opens themselves, shown as a normal
// window until its tab closes. There is deliberately no show/hide
// toggle for the window (user correction 2026-12-20: the toggle they
// asked for is live caption on/off, not the window).
static void ApplyChromeWindowMode() {
    HWND hwnd = FindChromeWindow();
    if (!hwnd) hwnd = FindChromeWindowEarly();
    if (!hwnd) return;
    if (g_captionSettingsOpen) MakeChromeNormal(hwnd, true);
    else MakeChromeGhost(hwnd);
}
// While ghost-hidden, re-apply if Chrome reset the attributes (tab
// switch, its own show/hide). Called from the main timer; no focus steal.
static bool EnsureChromeGhost() {
    if (g_captionSettingsOpen) return false;
    HWND hwnd = FindChromeWindow();
    if (!hwnd) hwnd = FindChromeWindowEarly();
    if (!hwnd) return false;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    COLORREF key = 0; BYTE alpha = 255; DWORD flags = 0;
    bool layered = GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags) &&
                   (flags & LWA_ALPHA) && alpha == 0;
    bool ok = layered &&
              (ex & WS_EX_TOOLWINDOW) && (ex & WS_EX_TRANSPARENT) &&
              !(ex & WS_EX_APPWINDOW) && (ex & WS_EX_TOPMOST);
    if (!ok) { MakeChromeGhost(hwnd); return true; }
    return false;
}
static std::atomic<bool> g_chromeShowThread{false};
static void ApplyChromeWindowModeSoon() {
    if (g_chromeShowThread.exchange(true)) return;
    std::thread([]() {
        struct Guard { ~Guard() { g_chromeShowThread = false; } } guard;
        HWND hwnd = nullptr;
        // Fast poll first: ghost attributes must land before first paint.
        for (int i = 0; i < 600 && g_running && !hwnd; i++) {
            hwnd = FindChromeWindowEarly();
            if (!hwnd) Sleep(5);
        }
        for (int i = 0; i < 100 && g_running && !hwnd; i++) {
            hwnd = FindChromeWindow();
            if (!hwnd) Sleep(100);
        }
        if (!hwnd) return;
        ApplyChromeWindowMode();
        Sleep(300);
        ApplyChromeWindowMode();  // Chrome may reset styles during startup
    }).detach();
}

// ---------- caption settings (DevTools endpoint) ----------
// Chrome silently drops chrome:// URLs passed on the command line
// (verified in EasyPlayer, 2026-12-20), so the accessibility page is
// opened through the running instance's DevTools HTTP endpoint. The
// endpoint is keep-alive, so responses are framed by Content-Length /
// chunked and returned as soon as the body is complete (reading until
// close burned the full timeout per request).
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
                    std::string& response, DWORD timeoutMs = 3000) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    DWORD timeout = timeoutMs;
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
static bool CaptionSettingsTabOpen() {
    int port = ReadDevToolsPort(ChromeProfileDir());
    if (port == 0) return false;
    std::string list;
    return CdpHttp(port, "GET", "/json/list", list) &&
           list.find("\"url\": \"chrome://settings/accessibility") != std::string::npos;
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
    std::wstring err;
    if (!LaunchChrome(err)) return false;
    for (int attempt = 0; attempt < 10; attempt++) {
        Sleep(500);
        if (OpenCaptionSettingsViaCdp(profile)) return true;
    }
    return false;
}


// ---------- Chrome live caption on/off ----------
// The main-bar/menu toggle turns Chrome's live caption itself on/off,
// not the (always ghost-hidden) Chrome window. It flips the real
// accessibility.captions.live_caption_enabled preference by clicking
// the actual toggle in chrome://settings/accessibility through CDP,
// matched by pref key (not label text, so UI language does not matter).
// Measured 2026-12-20 in a temp profile: click flips checked state in
// <1s and the value persists in Preferences (true->false and back).
// The settings tab is created in the ghost window, so nothing shows on
// screen; it is closed afterwards unless the user already had it open.
// On failure the caller reverts the toggle state.
// Turning captions back ON needs more than the pref flip: measured
// 2026-12-21, after off->on the pref and live_translate were both true
// again yet no bubble returned for the already-playing audio element.
// Live Caption attaches per media playback session, so re-enabling
// must restart the Chrome audio stream at the current position (new
// load while the pref is on and the audio tab is foreground again).
// The restart is scheduled in WM_APP_CAPTION_TOGGLE_DONE and executed
// by SyncTick; video (mpv) never pauses for it.
static int ParseCaptionPref(const std::string& json) {
    size_t p = json.find("\"live_caption_enabled\"");
    if (p == std::string::npos) return -1;
    p = json.find(':', p);
    if (p == std::string::npos) return -1;
    while (p + 1 < json.size() && (json[p + 1] == ' ' || json[p + 1] == '\t')) p++;
    if (json.compare(p + 1, 4, "true") == 0) return 1;
    if (json.compare(p + 1, 5, "false") == 0) return 0;
    return -1;
}
static int ReadCaptionPrefFromProfile() {
    std::wstring path = ChromeProfileDir() + L"\\Default\\Preferences";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return -1;
    std::string s;
    char buf[65536];
    DWORD got = 0;
    while (s.size() < 8 * 1024 * 1024 &&
           ReadFile(f, buf, sizeof buf, &got, nullptr) && got > 0)
        s.append(buf, got);
    CloseHandle(f);
    return ParseCaptionPref(s);
}

static void CaptionToggleLog(const std::string& line);
// Minimal CDP websocket client (WinHTTP) for Runtime.evaluate.
struct CdpWs {
    HINTERNET session = nullptr, connect = nullptr, request = nullptr, ws = nullptr;
    ~CdpWs() { Close(); }
    void Close() {
        if (ws) {
            WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS,
                                  nullptr, 0);
            WinHttpCloseHandle(ws);
            ws = nullptr;
        }
        if (request) { WinHttpCloseHandle(request); request = nullptr; }
        if (connect) { WinHttpCloseHandle(connect); connect = nullptr; }
        if (session) { WinHttpCloseHandle(session); session = nullptr; }
    }
    bool Open(int port, const std::string& path) {
        session = WinHttpOpen(L"EasyPlayer", WINHTTP_ACCESS_TYPE_NO_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session) return false;
        connect = WinHttpConnect(session, L"127.0.0.1", (INTERNET_PORT)port, 0);
        if (!connect) return false;
        request = WinHttpOpenRequest(connect, L"GET", Utf8ToWide(path).c_str(),
                                     nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
        if (!request) return false;
        DWORD timeout = 5000;
        WinHttpSetOption(request, WINHTTP_OPTION_RECEIVE_TIMEOUT,
                         &timeout, sizeof timeout);
        WinHttpSetOption(request, WINHTTP_OPTION_SEND_TIMEOUT,
                         &timeout, sizeof timeout);
        if (!WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET,
                              nullptr, 0))
            return false;
        if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
            return false;
        if (!WinHttpReceiveResponse(request, nullptr)) return false;
        ws = WinHttpWebSocketCompleteUpgrade(request, 0);
        return ws != nullptr;
    }
    bool Send(const std::string& text) {
        return ws && WinHttpWebSocketSend(
                   ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                   (PVOID)text.data(), (DWORD)text.size()) == ERROR_SUCCESS;
    }
    bool Recv(std::string& out) {
        out.clear();
        char buf[16384];
        for (;;) {
            DWORD got = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
            DWORD r = WinHttpWebSocketReceive(ws, buf, sizeof buf, &got, &type);
            if (r != ERROR_SUCCESS) {
                CaptionToggleLog("ws recv error=" + std::to_string(r));
                return false;
            }
            if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) return false;
            out.append(buf, got);
            if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
                type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE)
                return true;
            if (out.size() > 4 * 1024 * 1024) return false;
        }
    }
};
// Evaluate JS, return its string value (our expressions return simple
// ASCII status strings). Skips CDP event messages until the reply id.
static int CdpEval(CdpWs& ws, int& nextId, const std::string& expr,
                   std::string& value) {
    int id = nextId++;
    std::string req = "{\"id\":" + std::to_string(id) +
        ",\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"" +
        JsonEscape(expr) + "\",\"returnByValue\":true,\"awaitPromise\":true}}";
    if (!ws.Send(req)) {
        CaptionToggleLog("ws send FAILED err=" + std::to_string(GetLastError()));
        return -1;
    }
    std::string prefix = "{\"id\":" + std::to_string(id) + ",";
    for (int i = 0; i < 100; i++) {
        std::string msg;
        if (!ws.Recv(msg)) return -1;
        if (msg.rfind(prefix, 0) != 0) continue;
        size_t p = msg.find("\"value\":\"");
        if (p == std::string::npos) { value.clear(); return 0; }
        p += 9;
        value.clear();
        for (size_t k = p; k < msg.size(); k++) {
            if (msg[k] == '\\' && k + 1 < msg.size()) { value += msg[++k]; continue; }
            if (msg[k] == '"') break;
            value += msg[k];
        }
        return 1;
    }
    return 0;
}
static const char* kCaptionFindJs =
    "(() => { let t=null;"
    "(function walk(root,d){ if(!root||d>30||t) return;"
    "for(const el of root.querySelectorAll('*')){"
    "if(el.tagName && el.tagName.toLowerCase()==='settings-toggle-button' &&"
    "el.pref && el.pref.key==='accessibility.captions.live_caption_enabled')"
    "{ t=el; return; }"
    "if(el.shadowRoot) walk(el.shadowRoot,d+1); if(t) return; } })(document,0);"
    "return t ? ('checked='+t.checked) : 'not-found'; })()";
static const char* kCaptionClickJs =
    "(() => { let t=null;"
    "(function walk(root,d){ if(!root||d>30||t) return;"
    "for(const el of root.querySelectorAll('*')){"
    "if(el.tagName && el.tagName.toLowerCase()==='settings-toggle-button' &&"
    "el.pref && el.pref.key==='accessibility.captions.live_caption_enabled')"
    "{ t=el; return; }"
    "if(el.shadowRoot) walk(el.shadowRoot,d+1); if(t) return; } })(document,0);"
    "if(!t) return 'not-found';"
    "const inner=t.shadowRoot && t.shadowRoot.querySelector('cr-toggle');"
    "if(inner) inner.click(); else t.click();"
    "return 'clicked'; })()";

// The settings page exposes chrome.settingsPrivate; setting the pref
// directly avoids depending on the settings UI being built (a restored
// background tab in the ghost window may never build its DOM, measured
// 2026-12-20: toggle not-found even after activate+reload). DOM click
// remains as fallback.
static const char* kCaptionGetPrefJs =
    "new Promise(r=>{try{if(!chrome.settingsPrivate){r('not-ready');return;}"
    "chrome.settingsPrivate.getPref("
    "'accessibility.captions.live_caption_enabled',"
    "p=>r('checked='+(p&&p.value)));}catch(e){r('err:'+e.message)}})";
static std::string CaptionSetPrefJs(bool desired) {
    return std::string(
        "new Promise(r=>{try{chrome.settingsPrivate.setPref("
        "'accessibility.captions.live_caption_enabled',") +
        (desired ? "true" : "false") +
        ",()=>r('set:'+(chrome.runtime.lastError?"
        "chrome.runtime.lastError.message:'ok')));"
        "}catch(e){r('err:'+e.message)}})";
}

// Extract a target id from a /json/list or /json/new response. When
// urlNeedle is given, the id of the object containing that URL.
static std::string CdpTargetId(const std::string& json,
                               const std::string& urlNeedle) {
    size_t upos = urlNeedle.empty() ? std::string::npos : json.find(urlNeedle);
    size_t obj = (upos == std::string::npos) ? 0 : json.rfind('{', upos);
    if (obj == std::string::npos) obj = 0;
    size_t ipos = json.find("\"id\": \"", obj);
    if (ipos == std::string::npos) return "";
    if (upos != std::string::npos && ipos > upos) return "";
    size_t begin = ipos + 7;
    size_t end = json.find('"', begin);
    return end == std::string::npos ? "" : json.substr(begin, end - begin);
}

static void CaptionToggleLog(const std::string& line) {
    std::wstring path = AppDataDir() + L"\\caption-toggle.log";
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 256 * 1024) {
        CloseHandle(f);
        f = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
    }
    std::string out = line + "\n";
    DWORD w = 0;
    WriteFile(f, out.data(), (DWORD)out.size(), &w, nullptr);
    CloseHandle(f);
}
// Generic CDP method call over an open websocket; returns the raw
// reply message for the request id (empty on failure).
static std::string CdpCall(CdpWs& ws, int& nextId, const std::string& method,
                           const std::string& paramsJson) {
    int id = nextId++;
    std::string req = "{\"id\":" + std::to_string(id) +
        ",\"method\":\"" + method + "\",\"params\":" + paramsJson + "}";
    if (!ws.Send(req)) return "";
    std::string prefix = "{\"id\":" + std::to_string(id) + ",";
    for (int i = 0; i < 100; i++) {
        std::string msg;
        if (!ws.Recv(msg)) return "";
        if (msg.rfind(prefix, 0) == 0) return msg;
    }
    return "";
}
// Create the settings tab in the BACKGROUND via the browser-level
// DevTools endpoint. Foregrounding it (the old /json/new + activate
// flow) made Chrome touch the ghost window and the settings page
// showed partially on screen during toggles (user report 2026-12-21:
// "설정창이 다보이지도 않고 위쪽 부분만 보이는것도 이상하고").
// A background tab never activates the window and the audio page
// stays foreground/visible. Returns target id or "".
static std::string CdpCreateBackgroundSettingsTab(int port) {
    std::string ver;
    if (!CdpHttp(port, "GET", "/json/version", ver)) return "";
    size_t p = ver.find("/devtools/browser/");
    if (p == std::string::npos) return "";
    size_t e = ver.find('"', p);
    if (e == std::string::npos) return "";
    CdpWs ws;
    if (!ws.Open(port, ver.substr(p, e - p))) return "";
    int nextId = 1;
    std::string resp = CdpCall(ws, nextId, "Target.createTarget",
        "{\"url\":\"chrome://settings/accessibility\",\"background\":true}");
    size_t tp = resp.find("\"targetId\":\"");
    if (tp == std::string::npos) return "";
    tp += 12;
    size_t te = resp.find('"', tp);
    return te == std::string::npos ? "" : resp.substr(tp, te - tp);
}
static void LogGhostState(const char* tag) {
    HWND hwnd = FindChromeWindow();
    if (!hwnd) hwnd = FindChromeWindowEarly();
    if (!hwnd) { CaptionToggleLog(std::string("ghost ") + tag + ": no window"); return; }
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    COLORREF key = 0; BYTE alpha = 255; DWORD flags = 0;
    bool layered = GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags) &&
                   (flags & LWA_ALPHA);
    RECT rc{};
    GetWindowRect(hwnd, &rc);
    char b[256];
    snprintf(b, sizeof b,
             "ghost %s: alpha=%d layered=%d exstyle=0x%llx rect=%ld,%ld %ldx%ld",
             tag, layered ? (int)alpha : -1, layered ? 1 : 0,
             (unsigned long long)ex, rc.left, rc.top,
             rc.right - rc.left, rc.bottom - rc.top);
    CaptionToggleLog(b);
}
static bool SetChromeCaptionPref(bool desired) {
    CaptionToggleLog(std::string("apply desired=") + (desired ? "on" : "off"));
    std::wstring profile = ChromeProfileDir();
    for (int attempt = 0; attempt < 2; attempt++) {
        int port = 0;
        for (int i = 0; i < 50; i++) {
            port = ReadDevToolsPort(profile);
            std::string ver;
            bool verOk = port != 0 &&
                CdpHttp(port, "GET", "/json/version", ver, 700) &&
                ver.find("webSocketDebuggerUrl") != std::string::npos;
            if (i % 10 == 0)
                CaptionToggleLog("port candidate=" + std::to_string(port) +
                                 (verOk ? " ok" : " invalid resp=" +
                                  ver.substr(0, 120)));
            if (verOk) break;
            port = 0;
            bool chromeAlive;
            { std::lock_guard<std::mutex> lk(g_st.mu); chromeAlive = g_st.chromeConnected; }
            if (i == 10 && !chromeAlive && !FindChromeWindowEarly()) {
                // No Chrome at all: launch it (ghost). If the audio page
                // is connected or a window exists, the port file is just
                // stale; keep waiting instead of relaunching.
                std::wstring err;
                if (!LaunchChrome(err)) return false;
                ApplyChromeWindowModeSoon();
            }
            Sleep(200);
        }
        if (port == 0) { CaptionToggleLog("no devtools port"); continue; }
        CaptionToggleLog("port=" + std::to_string(port) +
                         " attempt=" + std::to_string(attempt));
        std::string list;
        std::string targetId;
        bool created = false;
        bool background = false;
        LogGhostState("before");
        bool listOk = CdpHttp(port, "GET", "/json/list", list);
        CaptionToggleLog(std::string("list ") + (listOk ? "ok" : "FAILED") +
                         " bytes=" + std::to_string(list.size()));
        if (listOk)
            targetId = CdpTargetId(list, "\"url\": \"chrome://settings/accessibility");
        // A restored settings tab is lazy/broken (no UI, no
        // settingsPrivate; measured 2026-12-20). Prefer a fresh tab
        // unless the user is looking at the page themselves. Create the
        // fresh tab before closing the old one: closing the window's
        // only tab exits the Chrome instance.
        std::string oldTargetId;
        if (!targetId.empty() && !g_captionSettingsOpen) {
            oldTargetId = targetId;
            targetId.clear();
        }
        if (targetId.empty() && !g_captionSettingsOpen) {
            targetId = CdpCreateBackgroundSettingsTab(port);
            if (!targetId.empty()) {
                created = true;
                background = true;
                CaptionToggleLog("create background tab ok");
                if (!oldTargetId.empty()) {
                    std::string resp;
                    CdpHttp(port, "GET", "/json/close/" + oldTargetId, resp);
                }
            } else {
                CaptionToggleLog("create background tab FAILED, falling back");
            }
        }
        if (targetId.empty()) {
            std::string createdResp;
            bool createOk = false;
            for (int k = 0; k < 6 && !createOk; k++) {
                createOk = CdpHttp(port, "PUT",
                         "/json/new?chrome://settings/accessibility", createdResp);
                if (!createOk) Sleep(600);
            }
            CaptionToggleLog(std::string("create tab ") +
                             (createOk ? "ok" : "FAILED") + " resp=" +
                             createdResp.substr(0, 160));
            if (!createOk) continue;
            targetId = CdpTargetId(createdResp, "");
            created = true;
            if (targetId.empty()) {
                CaptionToggleLog("create tab failed");
                targetId = oldTargetId;  // fall back to the existing tab
                created = false;
                if (targetId.empty()) continue;
            } else if (!oldTargetId.empty()) {
                std::string resp;
                CdpHttp(port, "GET", "/json/close/" + oldTargetId, resp);
            }
        }
        bool ok = false;
        CaptionToggleLog("target=" + targetId + (created ? " created" : " existing"));
        if (!created) {
            // Existing tab (user has settings open): bring it forward.
            // A freshly created tab is already foreground, and a
            // background tab must stay background; activating either
            // made Chrome reset the ghost attributes and the settings
            // page showed partially during toggles (2026-12-21).
            std::string act;
            CdpHttp(port, "GET", "/json/activate/" + targetId, act);
        }
        LogGhostState("tab-open");
        {
            CdpWs ws;
            bool wsOk = ws.Open(port, "/devtools/page/" + targetId);
            CaptionToggleLog(wsOk ? "ws open ok" : "ws open FAILED");
            if (wsOk) {
                int nextId = 1;
                std::string v;
                // Primary: settingsPrivate get/set pref.
                for (int i = 0; i < 25 && !ok; i++) {
                    int r = CdpEval(ws, nextId, kCaptionGetPrefJs, v);
                    if (r < 0) break;
                    if (r > 0 && v.rfind("checked=", 0) == 0) {
                        bool cur = v == "checked=true";
                        CaptionToggleLog("getPref: " + v);
                        if (cur == desired) { ok = true; break; }
                        std::string sv;
                        if (CdpEval(ws, nextId, CaptionSetPrefJs(desired), sv) > 0)
                            CaptionToggleLog("setPref: " + sv);
                        for (int k = 0; k < 40; k++) {
                            Sleep(300);
                            if (CdpEval(ws, nextId, kCaptionGetPrefJs, v) > 0 &&
                                v == (desired ? "checked=true" : "checked=false")) {
                                ok = true;
                                break;
                            }
                        }
                        break;
                    }
                    if (r > 0 && !v.empty() && v != "not-ready") {
                        CaptionToggleLog("getPref: " + v);
                        if (v.rfind("err:", 0) == 0) break;
                    }
                    v.clear();
                    Sleep(400);
                }
                if (!ok) {
                // Wait for the settings UI to build the toggle.
                for (int i = 0; i < 10; i++) {
                    int r = CdpEval(ws, nextId, kCaptionFindJs, v);
                    if (r < 0) { v.clear(); break; }
                    if (r > 0 && v.rfind("checked=", 0) == 0) break;
                    v.clear();
                    Sleep(400);
                }
                if (v.rfind("checked=", 0) != 0) {
                    std::string rv;
                    CdpEval(ws, nextId, "location.reload(); 'reloading'", rv);
                    CaptionToggleLog("toggle not found, reloading settings page");
                    for (int i = 0; i < 20; i++) {
                        Sleep(400);
                        int r = CdpEval(ws, nextId, kCaptionFindJs, v);
                        if (r < 0) { v.clear(); break; }
                        if (r > 0 && v.rfind("checked=", 0) == 0) break;
                        v.clear();
                    }
                }
                CaptionToggleLog("find: " + (v.empty() ? std::string("(none)") : v));
                if (v.rfind("checked=", 0) == 0) {
                    bool cur = v == "checked=true";
                    if (cur == desired) {
                        ok = true;
                    } else if (CdpEval(ws, nextId, kCaptionClickJs, v) > 0 &&
                               v == "clicked") {
                        CaptionToggleLog("clicked");
                        for (int i = 0; i < 40; i++) {
                            Sleep(300);
                            if (CdpEval(ws, nextId, kCaptionFindJs, v) > 0 &&
                                v == (desired ? "checked=true" : "checked=false")) {
                                ok = true;
                                break;
                            }
                        }
                    }
                }
                }  // if (!ok) DOM fallback
            }
        }
        // Close the tab unless the user is looking at it themselves
        // (caption settings opened from the UI). A leftover background
        // settings tab would keep the audio page hidden.
        if (created || !g_captionSettingsOpen) {
            std::string list2;
            int pages = 0;
            if (CdpHttp(port, "GET", "/json/list", list2)) {
                size_t pos = 0;
                while ((pos = list2.find("\"type\": \"page\"", pos)) != std::string::npos) {
                    pages++;
                    pos += 8;
                }
            }
            if (pages >= 2) {
                std::string closeResp;
                CdpHttp(port, "GET", "/json/close/" + targetId, closeResp);
                // If the settings tab was foregrounded it hid the
                // audio page; bring the audio page back so it is
                // "visible" again before any caption re-enable stream
                // restart. A background settings tab never hid it, and
                // activating anything can make Chrome touch the ghost
                // window, so skip it then.
                if (!background) {
                Sleep(200);
                std::string list3;
                if (CdpHttp(port, "GET", "/json/list", list3)) {
                    std::string audioId = CdpTargetId(list3, "audio-page");
                    if (!audioId.empty() && audioId != targetId) {
                        std::string act;
                        CdpHttp(port, "GET", "/json/activate/" + audioId, act);
                        CaptionToggleLog("audio tab re-activated");
                    }
                }
                }
            }
            LogGhostState("after");
        }
        CaptionToggleLog(ok ? "result ok" : "result FAILED");
        if (ok) return true;
    }
    return false;
}

static std::atomic<int> g_captionApplyPending{-1};
static std::atomic<bool> g_captionApplyBusy{false};
static void RequestCaptionPrefApply(bool desired) {
    g_captionApplyPending = desired ? 1 : 0;
    if (g_captionApplyBusy.exchange(true)) return;
    std::thread([]() {
        for (;;) {
            int want = g_captionApplyPending.exchange(-1);
            if (want < 0) break;
            // Guard: while the toggle runs, keep re-asserting the
            // ghost attributes every 10ms. If Chrome resets alpha/
            // styles when tabs are created/closed, the settings page
            // must not show even partially (user report 2026-12-21).
            std::atomic<bool> guardStop{false};
            std::atomic<int> guardFixes{0};
            std::thread guard([&]() {
                while (!guardStop.load()) {
                    if (EnsureChromeGhost()) guardFixes++;
                    Sleep(10);
                }
            });
            bool ok = SetChromeCaptionPref(want != 0);
            guardStop = true;
            guard.join();
            if (guardFixes.load() > 0)
                CaptionToggleLog("ghost guard re-applied x" +
                                 std::to_string(guardFixes.load()));
            if (g_main)
                PostMessageW(g_main, WM_APP_CAPTION_TOGGLE_DONE,
                             ok ? 1 : 0, (LPARAM)want);
            if (g_captionApplyPending.load() < 0) break;
        }
        g_captionApplyBusy = false;
        int want = g_captionApplyPending.load();
        if (want >= 0) RequestCaptionPrefApply(want != 0);
    }).detach();
}
static void SetChromeCaption(bool on) {
    g_set.captionOn = on;
    SaveSettings();
    RequestCaptionPrefApply(on);
    if (g_main) PostMessageW(g_main, WM_APP_UPDATE, 0, 0);
}
static void ToggleChromeCaption() { SetChromeCaption(!g_set.captionOn); }
// If the saved toggle disagrees with the profile preference (user
// changed it in Chrome settings), re-apply the saved state at startup.
static void SyncCaptionPrefOnStartup() {
    int pref = ReadCaptionPrefFromProfile();
    if (pref >= 0 && (pref != 0) != g_set.captionOn)
        RequestCaptionPrefApply(g_set.captionOn);
}

// ---------- file association (user opt-in only) ----------
// Never registered during install or on first launch. easyinstall calls
// "<exe> --register" during install; that is a no-op. Registration
// happens only when the user turns it on in settings; the choice is
// saved and enforced on startup. The user's default program
// (UserChoice) is never touched.
static const wchar_t* kAssocExts[] = {
    L".mp4",L".mkv",L".webm",L".mov",L".m4v",L".avi",L".wmv",L".asf",
    L".ts",L".m2ts",L".mts",L".flv",L".mpg",L".mpeg",L".vob",L".divx",
    L".3gp",L".ogv",L".mp3",L".wav",L".ogg",L".flac",L".m4a",L".wma",L".mka"};
static void RegisterFileAssoc() {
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
    for (auto e : kAssocExts) {
        setVal(std::wstring(L"Software\\Classes\\") + e + L"\\OpenWithProgids",
               L"EasyPlayer.Video", L"");
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}
static void UnregisterFileAssoc() {
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\EasyPlayer.Video");
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\Applications\\EasyPlayer.exe");
    for (auto e : kAssocExts) {
        HKEY h = nullptr;
        std::wstring key = std::wstring(L"Software\\Classes\\") + e + L"\\OpenWithProgids";
        if (RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0,
                          KEY_SET_VALUE, &h) == ERROR_SUCCESS) {
            RegDeleteValueW(h, L"EasyPlayer.Video");
            RegCloseKey(h);
        }
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}
static void ApplyFileAssocChoiceOnStartup() {
    if (g_set.fileAssoc == 1) RegisterFileAssoc();
    else UnregisterFileAssoc();
}

// ---------- update check / install ----------
// Reuses the shared AiOpenUpdater helpers (manifest fetch, version
// compare, download, SHA-256). A newer version only lights the update
// button on the main bar; nothing downloads or exits until the user
// presses update in settings. The manifest entry is the existing
// "easyplayer" one, so v1.1.17 installs update to this v2 line.
struct UpdateState {
    std::string state = "idle";  // idle|checking|uptodate|available|downloading|installing|ready|error
    std::wstring latest;
    std::string error;
    long long downloaded = 0;
    long long total = 0;
    bool busy = false;
};
static UpdateState g_update;
static std::mutex g_updateMutex;
static AiOpenUpdater::ProgramUpdateInfo g_updateInfo;
static std::wstring g_updateManifestOverride;  // selftest only
static std::wstring g_updateCurrentOverride;   // selftest only
static bool g_updateNoLaunch = false;          // selftest only

static std::wstring UpdateCurrentVersion() {
    return g_updateCurrentOverride.empty() ? kAppVersion : g_updateCurrentOverride;
}
static std::wstring UpdateManifestUrl() {
    return g_updateManifestOverride.empty() ? AiOpenUpdater::kManifestUrl
                                            : g_updateManifestOverride;
}
static void SetUpdateState(const std::string& state, const std::string& error = "") {
    {
        std::lock_guard<std::mutex> lk(g_updateMutex);
        g_update.state = state;
        g_update.error = error;
        if (state != "downloading") {
            g_update.downloaded = 0;
            g_update.total = 0;
        }
    }
    if (g_main) PostMessageW(g_main, WM_APP_UPDATE, 0, 0);
}
static AiOpenUpdater::CheckStatus CheckUpdateSync(
        const std::wstring& manifestUrl, const std::wstring& current,
        AiOpenUpdater::ProgramUpdateInfo& info) {
    std::string body;
    if (!AiOpenUpdater::detail::httpGetToString(manifestUrl, body))
        return AiOpenUpdater::CheckStatus::Error;
    std::string programsObj, appObj;
    if (!AiOpenUpdater::detail::extractJsonObject(body, "programs", programsObj) ||
        !AiOpenUpdater::detail::extractJsonObject(programsObj, "easyplayer", appObj))
        return AiOpenUpdater::CheckStatus::Error;
    info.version = AiOpenUpdater::detail::extractJsonString(appObj, "version");
    info.setupUrl = AiOpenUpdater::detail::extractJsonString(appObj, "setup_url");
    info.setupSha256 = AiOpenUpdater::detail::toLower(
        AiOpenUpdater::detail::extractJsonString(appObj, "setup_sha256"));
    if (info.version.empty()) return AiOpenUpdater::CheckStatus::Error;
    if (AiOpenUpdater::detail::compareVersions(current, info.version) < 0)
        return AiOpenUpdater::CheckStatus::UpdateAvailable;
    return AiOpenUpdater::CheckStatus::UpToDate;
}
static bool BeginUpdateBusy() {
    std::lock_guard<std::mutex> lk(g_updateMutex);
    if (g_update.busy) return false;
    g_update.busy = true;
    return true;
}
static void EndUpdateBusy() {
    std::lock_guard<std::mutex> lk(g_updateMutex);
    g_update.busy = false;
}
static void StartUpdateCheck() {
    if (!BeginUpdateBusy()) return;
    SetUpdateState("checking");
    std::thread([]() {
        AiOpenUpdater::ProgramUpdateInfo info;
        AiOpenUpdater::CheckStatus st =
            CheckUpdateSync(UpdateManifestUrl(), UpdateCurrentVersion(), info);
        {
            std::lock_guard<std::mutex> lk(g_updateMutex);
            if (st != AiOpenUpdater::CheckStatus::Error) {
                g_updateInfo = info;
                g_update.latest = info.version;
            }
        }
        EndUpdateBusy();
        if (st == AiOpenUpdater::CheckStatus::UpdateAvailable)
            SetUpdateState("available");
        else if (st == AiOpenUpdater::CheckStatus::UpToDate)
            SetUpdateState("uptodate");
        else
            SetUpdateState("error", "서버에서 최신 버전 정보를 가져오지 못했습니다.");
    }).detach();
}
// Download + SHA-256 verify. Returns 0 ok (tempFile ready), 1 download
// failed, 2 hash mismatch (file deleted, never executed).
static int DownloadAndVerifyUpdate(const AiOpenUpdater::ProgramUpdateInfo& info,
                                   std::wstring& tempFile) {
    wchar_t tempDir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempDir);
    tempFile = std::wstring(tempDir) + L"aiopen_easyplayer_v" + info.version + L"_Setup.exe";
    std::wstring actualHash;
    long long lastPct = -1;
    bool dlOk = AiOpenUpdater::detail::httpDownloadToFileAndHash(
        info.setupUrl, tempFile, actualHash,
        [&lastPct](uint64_t d, uint64_t t) {
            long long pct = t > 0 ? (long long)(d * 100 / t) : 0;
            if (pct == lastPct) return;
            lastPct = pct;
            {
                std::lock_guard<std::mutex> lk(g_updateMutex);
                g_update.downloaded = (long long)d;
                g_update.total = (long long)t;
            }
            if (g_main) PostMessageW(g_main, WM_APP_UPDATE, 0, 0);
        });
    if (!dlOk) {
        DeleteFileW(tempFile.c_str());
        return 1;
    }
    if (actualHash != info.setupSha256) {
        DeleteFileW(tempFile.c_str());
        return 2;
    }
    return 0;
}
static void StartUpdateInstall() {
    AiOpenUpdater::ProgramUpdateInfo info;
    {
        std::lock_guard<std::mutex> lk(g_updateMutex);
        if (g_update.busy || g_update.state != "available") return;
        info = g_updateInfo;
    }
    if (info.setupUrl.empty() || info.setupSha256.empty()) {
        SetUpdateState("error", "업데이트 파일 정보(다운로드 주소/해시)가 없어 중단했습니다.");
        return;
    }
    if (!BeginUpdateBusy()) return;
    SetUpdateState("downloading");
    std::thread([info]() {
        std::wstring tempFile;
        int r = DownloadAndVerifyUpdate(info, tempFile);
        if (r == 1) {
            EndUpdateBusy();
            SetUpdateState("error", "업데이트 파일 다운로드에 실패했습니다.");
            return;
        }
        if (r == 2) {
            EndUpdateBusy();
            SetUpdateState("error",
                "다운로드한 파일의 무결성(SHA-256) 검증에 실패해 실행하지 않았습니다.");
            return;
        }
        if (g_updateNoLaunch) {
            EndUpdateBusy();
            SetUpdateState("ready");
            return;
        }
        wchar_t tempDir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempDir);
        std::wstring exeDir = AiOpenUpdater::detail::getCurrentExeDir();
        bool isInstalled = AiOpenUpdater::detail::isInstalledInRegistryOrDir(
            L"EasyPlayer", exeDir);
        std::wstring params = L"--update --wait-pid " +
            std::to_wstring(GetCurrentProcessId());
        if (!isInstalled) params += L" --dir \"" + exeDir + L"\"";
        SHELLEXECUTEINFOW sei = { sizeof(sei) };
        sei.lpVerb = L"open";
        sei.lpFile = tempFile.c_str();
        sei.lpParameters = params.c_str();
        sei.lpDirectory = tempDir;
        sei.nShow = SW_SHOWNORMAL;
        if (!ShellExecuteExW(&sei)) {
            EndUpdateBusy();
            SetUpdateState("error", "설치 프로그램을 실행하지 못했습니다.");
            return;
        }
        SetUpdateState("installing");
        Sleep(600);
        EndUpdateBusy();
        if (g_main) PostMessageW(g_main, WM_CLOSE, 0, 0);
    }).detach();
}
static void StartUpdateLoop() {
    std::thread([]() {
        Sleep(10000);
        for (;;) {
            if (!g_running) return;
            StartUpdateCheck();
            for (int i = 0; i < 1800 && g_running; i++) Sleep(1000);
        }
    }).detach();
}

// ---------- playback / sync ----------
std::atomic<bool> g_pendingStart{false};
static long long g_pendingStartMs = 0;
static long long g_lastCorrectionMs = 0;
static long long g_lastSeekMs = 0;
// When captions are turned back on, the Chrome audio stream must be
// restarted at the current position for Live Caption to re-attach
// (see caption toggle section). Due time (ms), 0 = none scheduled.
static long long g_captionRestartDueMs = 0;
static void RefreshPlaylistUi();  // fwd
static void RefreshUi();          // fwd
static void SeekTo(double pos);   // fwd

static void SendLoadCmd(double pos, bool playing) {
    char j[256];
    snprintf(j, sizeof j, "{\"cmd\":\"load\",\"pos\":%.3f,\"playing\":%s,\"volume\":%.3f,\"muted\":%s,\"rate\":%.3f}",
             pos, playing ? "true" : "false", g_set.muted ? 0.0 : g_set.volume,
             ChromeMuted() ? "true" : "false", g_rate);
    BroadcastCmd(j);
}

// Same-folder same-name subtitle file (movie.srt, movie.ko.srt, ...).
// External subtitles win over embedded tracks when CC is on.
static std::wstring FindSameNameSubtitle(const std::wstring& mediaPath) {
    static const wchar_t* exts[] = {L".srt", L".vtt", L".ass", L".ssa", L".smi"};
    std::wstring dir = DirName(mediaPath);
    std::wstring stem = LowerW(StemName(mediaPath));
    std::wstring pattern = dir + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return L"";
    std::wstring best;
    int bestScore = -1;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = fd.cFileName;
        std::wstring low = LowerW(name);
        for (auto e : exts) {
            std::wstring ext = e;
            if (low.size() <= ext.size() ||
                low.compare(low.size() - ext.size(), ext.size(), ext) != 0)
                continue;
            std::wstring base = low.substr(0, low.size() - ext.size());
            int score = -1;
            if (base == stem) score = 100;
            else if (base.size() > stem.size() + 1 &&
                     base.compare(0, stem.size(), stem) == 0 &&
                     base[stem.size()] == L'.') {
                std::wstring suffix = base.substr(stem.size() + 1);
                score = (suffix == L"ko" || suffix == L"kor" || suffix == L"korean")
                            ? 90 : 50;
            }
            if (score > bestScore) {
                bestScore = score;
                best = dir + L"\\" + name;
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best;
}

static void RefreshTracks() {
    g_tracks.clear();
    int count = atoi(g_mpv.GetString("track-list/count").c_str());
    for (int i = 0; i < count; i++) {
        std::string p = "track-list/" + std::to_string(i) + "/";
        Track t;
        t.id = atoi(g_mpv.GetString(p + "id").c_str());
        std::string ff = g_mpv.GetString(p + "ff-index");
        t.ffIndex = ff.empty() ? -1 : atoi(ff.c_str());
        t.type = g_mpv.GetString(p + "type");
        t.lang = g_mpv.GetString(p + "lang");
        t.title = g_mpv.GetString(p + "title");
        t.codec = g_mpv.GetString(p + "codec");
        t.selected = g_mpv.GetString(p + "selected") == "yes";
        t.external = g_mpv.GetString(p + "external") == "yes";
        g_tracks.push_back(t);
    }
    // Keep the chrome-audio ffmpeg mapping on the selected audio track.
    for (auto& t : g_tracks) {
        if (t.type == "audio" && t.selected) {
            std::lock_guard<std::mutex> lk(g_st.mu);
            g_st.audioFfIndex = t.ffIndex;
        }
    }
}
static std::wstring TrackLabel(const Track& t) {
    std::wstring label = L"#" + std::to_wstring(t.id);
    if (!t.title.empty()) label += L" " + Utf8ToWide(t.title);
    if (!t.lang.empty() && t.lang != "und") label += L" [" + Utf8ToWide(t.lang) + L"]";
    if (!t.codec.empty()) label += L" " + Utf8ToWide(t.codec);
    if (t.external) label += L" (외부 파일)";
    return label;
}

// Apply CC on/off + subtitle choice for the current file. Called once
// the file's track list is known (and again on CC toggle).
static void ApplySubtitleSelection() {
    if (!g_set.ccOn) {
        g_mpv.SetProp("sid", "no");
        return;
    }
    std::wstring file;
    { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; }
    if (!g_externalSubAdded && !file.empty()) {
        std::wstring sub = FindSameNameSubtitle(file);
        if (!sub.empty()) {
            g_mpv.Cmd({"sub-add", WideToUtf8(sub), "select"});
            g_externalSubAdded = true;
            RefreshTracks();
            return;
        }
    }
    for (auto& t : g_tracks) {
        if (t.type == "sub") {
            g_mpv.SetProp("sid", std::to_string(t.id));
            return;
        }
    }
    g_mpv.SetProp("sid", "no");
}

static void LoadFileAt(int index) {
    if (index < 0 || index >= (int)g_playlist.size()) return;
    g_playIndex = index;
    std::wstring path = g_playlist[index];
    {
        std::lock_guard<std::mutex> lk(g_st.mu);
        g_st.file = path;
        g_st.hasFile = true;
        g_st.chromePos = 0;
        g_st.chromePaused = true;
        g_st.corrections = 0;
        g_st.audioFfIndex = -1;
        g_st.chromeErr.clear();
    }
    g_fileGen++;
    g_eofHandled = false;
    g_externalSubAdded = false;
    g_tracks.clear();
    // Handshake: open mpv paused, start chrome audio, then start mpv
    // at the position the audio actually reached.
    g_mpv.SetProp("pause", "yes");
    g_mpv.Cmd({"loadfile", WideToUtf8(path), "replace"});
    g_mpv.SetProp("mute", ChromeMuted() ? "no" : "yes");
    char vb[64];
    snprintf(vb, sizeof vb, "%.1f", g_set.muted ? 0.0 : g_set.volume * 100.0);
    g_mpv.SetProp("volume", vb);
    char rb[64];
    snprintf(rb, sizeof rb, "%.3f", g_rate);
    g_mpv.SetProp("speed", rb);
    SendLoadCmd(0, true);
    // Ghost-hidden window is "visible" to Chrome from the start, so
    // Live Caption attaches without ever showing the window. Just make
    // sure the ghost attributes are still in place.
    EnsureChromeGhost();
    g_pendingStart = true;
    g_pendingStartMs = NowMs();
    g_captionRestartDueMs = 0;  // this load already restarts the stream
    g_lastCorrectionMs = NowMs();
    g_pendingSubApply = true;
    g_pendingSubMs = NowMs();
    if (g_main) {
        SetWindowTextW(g_main, (std::wstring(kAppName) + L" - " + BaseName(path)).c_str());
    }
    RefreshPlaylistUi();
}
static void LoadFiles(const std::vector<std::wstring>& files) {
    if (files.empty()) return;
    g_playlist = files;
    LoadFileAt(0);
}

static void TogglePlay() {
    bool hasFile;
    { std::lock_guard<std::mutex> lk(g_st.mu); hasFile = g_st.hasFile; }
    if (!hasFile) return;
    if (g_mpv.GetFlag("eof-reached", false)) {
        SeekTo(0);
        g_mpv.SetProp("pause", "no");
        char j[128];
        snprintf(j, sizeof j, "{\"cmd\":\"play\",\"pos\":0}");
        BroadcastCmd(j);
        return;
    }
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
    double dur = g_mpv.GetDouble("duration", 0);
    if (dur > 0 && pos > dur) pos = dur;
    char b[64];
    snprintf(b, sizeof b, "%.3f", pos);
    g_mpv.Cmd({"seek", b, "absolute"});
    char j[128];
    snprintf(j, sizeof j, "{\"cmd\":\"seek\",\"pos\":%.3f}", pos);
    BroadcastCmd(j);
    g_lastSeekMs = NowMs();
    g_lastCorrectionMs = NowMs();
    g_eofHandled = false;
}
static void SeekRel(double delta) {
    SeekTo(g_mpv.GetDouble("time-pos", 0) + delta);
}
static void SetRate(double rate) {
    g_rate = rate;
    char b[64];
    snprintf(b, sizeof b, "%.3f", rate);
    g_mpv.SetProp("speed", b);
    char j[128];
    snprintf(j, sizeof j, "{\"cmd\":\"rate\",\"rate\":%.3f}", rate);
    BroadcastCmd(j);
    g_lastCorrectionMs = NowMs();
}
static void ApplyVolume() {
    char b[64];
    snprintf(b, sizeof b, "%.1f", g_set.muted ? 0.0 : g_set.volume * 100.0);
    g_mpv.SetProp("volume", b);
    g_mpv.SetProp("mute", ChromeMuted() ? "no" : "yes");
    char j[160];
    snprintf(j, sizeof j, "{\"cmd\":\"volume\",\"volume\":%.3f}",
             g_set.muted ? 0.0 : g_set.volume);
    BroadcastCmd(j);
    snprintf(j, sizeof j, "{\"cmd\":\"mute\",\"muted\":%s}",
             ChromeMuted() ? "true" : "false");
    BroadcastCmd(j);
}
static void SelectAudioTrack(const Track& t) {
    g_mpv.SetProp("aid", std::to_string(t.id));
    {
        std::lock_guard<std::mutex> lk(g_st.mu);
        g_st.audioFfIndex = t.ffIndex;
    }
    // Chrome audio must follow the same track: reload its stream.
    SendLoadCmd(g_mpv.GetDouble("time-pos", 0), !g_mpv.GetFlag("pause", false));
    g_lastCorrectionMs = NowMs();
    RefreshTracks();
}
static void SelectSubTrack(const Track& t) {
    g_set.ccOn = true;
    SaveSettings();
    g_mpv.SetProp("sid", std::to_string(t.id));
    RefreshTracks();
}
static void ToggleCc() {
    g_set.ccOn = !g_set.ccOn;
    SaveSettings();
    RefreshTracks();
    ApplySubtitleSelection();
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

    if (g_pendingSubApply) {
        RefreshTracks();
        bool known = !g_tracks.empty() || g_mpv.GetDouble("duration", 0) > 0;
        if (known || now - g_pendingSubMs > 5000) {
            ApplySubtitleSelection();
            g_pendingSubApply = false;
        }
    }

    if (g_pendingStart) {
        bool chromePlaying = connected && !chromePaused && reportMs > g_pendingStartMs &&
                             chromePos > 0.15;
        if (chromePlaying) {
            char b[64];
            snprintf(b, sizeof b, "%.3f", chromePos);
            g_mpv.Cmd({"seek", b, "absolute"});
            g_mpv.SetProp("pause", "no");
            g_pendingStart = false;
            g_lastCorrectionMs = now;
        } else if (now - g_pendingStartMs > 12000) {
            g_mpv.SetProp("pause", "no");
            g_pendingStart = false;
            g_lastCorrectionMs = now;
        }
        return;
    }

    // Caption re-enable: restart the Chrome audio stream at the
    // current position so Live Caption re-attaches to a fresh media
    // session. Runs ~0.7s after the pref flip (settings tab closed,
    // audio tab foreground again). Video keeps playing; only the
    // audio reloads (brief loudnorm buffering, position unchanged).
    // If the user toggled off again meanwhile, skip it.
    if (g_captionRestartDueMs && now >= g_captionRestartDueMs) {
        g_captionRestartDueMs = 0;
        if (g_set.captionOn && !g_mpv.GetFlag("eof-reached", false)) {
            SendLoadCmd(mpvPos, !mpvPaused);
            g_lastCorrectionMs = now;
            CaptionToggleLog("audio stream restarted for caption re-attach");
        }
    }

    // End of file: advance the playlist.
    if (!g_eofHandled && g_mpv.GetFlag("eof-reached", false)) {
        g_eofHandled = true;
        BroadcastCmd("{\"cmd\":\"pause\"}");
        if (g_playIndex + 1 < (int)g_playlist.size()) {
            LoadFileAt(g_playIndex + 1);
        }
        return;
    }

    if (!connected || now - reportMs > 3000) return;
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
    if (!mpvPaused && !chromePaused) {
        double diff = chromePos - mpvPos;
        // Reload-seeking the Chrome stream stalls ~2.5s in loudnorm
        // buffering and interrupts the pending play() (AbortError shown
        // as "재생 시작 실패"), so a 0.8s threshold looped forever
        // (measured 2026-12-20). Nudge the audio rate instead and only
        // reload-seek on a large drift.
        static int nudge = 0;  // -1 slow, 0 normal, +1 fast
        if (std::fabs(diff) > 4.0 && now - g_lastCorrectionMs > 8000 &&
            now - g_lastSeekMs > 3000) {
            char j[128];
            snprintf(j, sizeof j, "{\"cmd\":\"seek\",\"pos\":%.3f}", mpvPos);
            BroadcastCmd(j);
            g_lastCorrectionMs = now;
            nudge = 0;
            std::lock_guard<std::mutex> lk(g_st.mu);
            g_st.corrections++;
        } else {
            int want = diff < -0.8 ? 1 : (diff > 0.8 ? -1 : (std::fabs(diff) < 0.35 ? 0 : nudge));
            if (want != nudge) {
                nudge = want;
                double r = g_rate * (nudge > 0 ? 1.15 : (nudge < 0 ? 0.85 : 1.0));
                char j[128];
                snprintf(j, sizeof j, "{\"cmd\":\"rate\",\"rate\":%.3f}", r);
                BroadcastCmd(j);
            }
        }
    }
}

// ---------- UI ----------
enum {
    ID_OPEN = 1001, ID_PLAY, ID_BACK, ID_FWD, ID_SPEED, ID_AUDIO, ID_CC,
    ID_PLAYLIST, ID_MUTE, ID_UPDATE, ID_FULL, ID_SETTINGS, ID_CAPTION_TOGGLE,
    ID_SEEK, ID_VOL, ID_STATUS, ID_TIME,
    ID_MENU_PLAY = 2001, ID_MENU_BACK, ID_MENU_FWD, ID_MENU_PLAYLIST,
    ID_MENU_FULL, ID_MENU_SETTINGS, ID_MENU_CAPTION, ID_MENU_CAPTION_TOGGLE,
    ID_MENU_CC_TOGGLE = 3300, ID_MENU_SUB_FILE = 3301,
    ID_SPEED_BASE = 3000, ID_AUDIO_BASE = 3100, ID_SUB_BASE = 3200
};
static const double kRates[] = {0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0};
static HWND g_btnPlay = nullptr, g_btnSpeed = nullptr, g_btnCc = nullptr;
static HWND g_btnMute = nullptr, g_btnUpdate = nullptr, g_btnCaption = nullptr;
static HWND g_seek = nullptr, g_vol = nullptr, g_status = nullptr, g_time = nullptr;
static HWND g_tooltip = nullptr;
static bool g_fullscreen = false;
static WINDOWPLACEMENT g_savedPlacement{sizeof(WINDOWPLACEMENT)};
static LONG_PTR g_savedStyle = 0;
static bool g_barVisible = true;
static long long g_lastMouseMs = 0;
static bool g_seekDragging = false;
static bool g_menuOpen = false;
static bool g_settingsOpen = false;
static bool g_cursorHidden = false;
static std::wstring g_statusNote;
static long long g_statusNoteMs = 0;
static const int BAR_H = 88;
static HFONT g_font = nullptr;
static HFONT g_iconFont = nullptr;

static void OpenSettingsDialog();       // fwd
static void OpenCaptionSettingsUi(HWND owner);  // fwd
static void TogglePlaylistWindow();     // fwd
static void DockPlaylistToMain();       // fwd
static HWND g_playlistWnd = nullptr;
static bool g_playlistWasOpen = false;

static void SetCursorHidden(bool hide) {
    if (hide == g_cursorHidden) return;
    g_cursorHidden = hide;
    ShowCursor(hide ? FALSE : TRUE);
}

static bool UpdateButtonVisible() {
    std::lock_guard<std::mutex> lk(g_updateMutex);
    return g_update.state == "available" || g_update.state == "downloading" ||
           g_update.state == "installing";
}

static void Layout() {
    if (!g_main) return;
    RECT rc;
    GetClientRect(g_main, &rc);
    int w = rc.right, h = rc.bottom;
    int barH = g_barVisible ? BAR_H : 0;
    if (g_video) {
        if (g_fullscreen) MoveWindow(g_video, 0, 0, w, h, TRUE);
        else MoveWindow(g_video, 0, 0, w, std::max(0, h - barH), TRUE);
    }
    int y = h - barH;
    auto mv = [&](HWND c, int x, int cy, int cw, int ch) {
        if (c) MoveWindow(c, x, y + cy, cw, ch, TRUE);
    };
    if (g_seek) mv(g_seek, 8, 2, std::max(50, w - 150), 24);
    if (g_time) mv(g_time, w - 138, 6, 130, 20);
    const int by = 30, bh = 32;
    int x = 8;
    auto btn = [&](HWND c, int cw) { mv(c, x, by, cw, bh); x += cw + 4; };
    btn(GetDlgItem(g_main, ID_OPEN), 36);
    btn(g_btnPlay, 40);
    btn(GetDlgItem(g_main, ID_BACK), 36);
    btn(GetDlgItem(g_main, ID_FWD), 36);
    // right group, anchored to the right edge:
    // speed, audio, CC (embedded subs), playlist, mute, volume(84px),
    // update?, chrome caption toggle, fullscreen, settings
    bool upd = UpdateButtonVisible();
    int rightW = 52 + 4 + 36 + 4 + 44 + 4 + 36 + 4 + 32 + 4 + 84 + 4 +
                 (upd ? 36 + 4 : 0) + 44 + 4 + 36 + 4 + 36;
    int rx = std::max(x + 8, w - 8 - rightW);
    auto rbtn = [&](HWND c, int cw) { mv(c, rx, by, cw, bh); rx += cw + 4; };
    rbtn(g_btnSpeed, 52);
    rbtn(GetDlgItem(g_main, ID_AUDIO), 36);
    rbtn(g_btnCc, 44);
    rbtn(GetDlgItem(g_main, ID_PLAYLIST), 36);
    rbtn(g_btnMute, 32);
    if (g_vol) mv(g_vol, rx, by + 3, 84, 26);
    rx += 84 + 4;
    if (g_btnUpdate) {
        mv(g_btnUpdate, rx, by, 36, bh);
        ShowWindow(g_btnUpdate, (g_barVisible && upd) ? SW_SHOW : SW_HIDE);
        if (upd) rx += 36 + 4;
    }
    rbtn(g_btnCaption, 44);
    rbtn(GetDlgItem(g_main, ID_FULL), 36);
    rbtn(GetDlgItem(g_main, ID_SETTINGS), 36);
    if (g_status) mv(g_status, 8, 66, std::max(50, w - 16), 20);
    int ids[] = {ID_OPEN, ID_PLAY, ID_BACK, ID_FWD, ID_SPEED, ID_AUDIO, ID_CC,
                 ID_PLAYLIST, ID_MUTE, ID_CAPTION_TOGGLE, ID_FULL, ID_SETTINGS,
                 ID_SEEK, ID_VOL, ID_STATUS, ID_TIME};
    for (int id : ids) {
        HWND c = GetDlgItem(g_main, id);
        if (c) ShowWindow(c, g_barVisible ? SW_SHOW : SW_HIDE);
    }
    // keep controls above the video in fullscreen overlay mode
    if (g_fullscreen && g_barVisible) {
        for (int id : ids) {
            HWND c = GetDlgItem(g_main, id);
            if (c) SetWindowPos(c, HWND_TOP, 0, 0, 0, 0,
                                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        if (g_btnUpdate && upd)
            SetWindowPos(g_btnUpdate, HWND_TOP, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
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
        g_playlistWasOpen = g_playlistWnd && IsWindowVisible(g_playlistWnd);
        if (g_playlistWasOpen) ShowWindow(g_playlistWnd, SW_HIDE);
    } else {
        SetWindowLongPtrW(g_main, GWL_STYLE, g_savedStyle);
        SetWindowPlacement(g_main, &g_savedPlacement);
        SetWindowPos(g_main, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        g_fullscreen = false;
        g_barVisible = true;
        SetCursorHidden(false);
        if (g_playlistWasOpen && g_playlistWnd) {
            ShowWindow(g_playlistWnd, SW_SHOW);
            DockPlaylistToMain();
        }
        g_playlistWasOpen = false;
    }
    Layout();
}

static std::vector<std::wstring> OpenFilesDialog(bool subtitleOnly) {
    std::vector<std::wstring> out;
    std::vector<wchar_t> buf(65536, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = subtitleOnly
        ? L"자막 파일\0*.srt;*.vtt;*.ass;*.ssa;*.smi\0모든 파일\0*.*\0"
        : L"영상 파일\0*.mp4;*.mkv;*.avi;*.mpg;*.mpeg;*.ts;*.m2ts;*.wmv;*.mov;*.webm;*.m4v;*.flv;*.vob;*.3gp;*.ogv;*.mp3;*.wav;*.ogg;*.flac;*.m4a;*.wma;*.mka\0모든 파일\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = (DWORD)buf.size();
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST |
                (subtitleOnly ? 0 : OFN_ALLOWMULTISELECT | OFN_EXPLORER);
    if (!GetOpenFileNameW(&ofn)) return out;
    std::wstring first = buf.data();
    const wchar_t* p = buf.data() + first.size() + 1;
    if (*p == L'\0') {
        out.push_back(first);
    } else {
        while (*p) {
            out.push_back(first + L"\\" + p);
            p += wcslen(p) + 1;
        }
    }
    return out;
}
static void OpenDialog() {
    auto files = OpenFilesDialog(false);
    if (!files.empty()) LoadFiles(files);
}
static void OpenSubtitleDialog() {
    auto files = OpenFilesDialog(true);
    if (files.empty()) return;
    g_set.ccOn = true;
    SaveSettings();
    g_mpv.Cmd({"sub-add", WideToUtf8(files[0]), "select"});
    g_externalSubAdded = true;
    RefreshTracks();
}

// ---------- menus ----------
static HMENU BuildSpeedMenu() {
    HMENU m = CreatePopupMenu();
    for (int i = 0; i < 7; i++) {
        wchar_t label[32];
        swprintf(label, 32, L"%.2gx", kRates[i]);
        UINT flags = MF_STRING | (std::fabs(g_rate - kRates[i]) < 0.001 ? MF_CHECKED : 0);
        AppendMenuW(m, flags, ID_SPEED_BASE + i, label);
    }
    return m;
}
static HMENU BuildAudioMenu() {
    RefreshTracks();
    HMENU m = CreatePopupMenu();
    int idx = 0;
    for (auto& t : g_tracks) {
        if (t.type != "audio") continue;
        AppendMenuW(m, MF_STRING | (t.selected ? MF_CHECKED : 0),
                    ID_AUDIO_BASE + idx, TrackLabel(t).c_str());
        idx++;
    }
    if (idx == 0) AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"오디오 트랙 없음");
    return m;
}
static HMENU BuildSubMenu() {
    RefreshTracks();
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (g_set.ccOn ? MF_CHECKED : 0),
                ID_MENU_CC_TOGGLE, L"내장 자막 켜기");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    int idx = 0;
    for (auto& t : g_tracks) {
        if (t.type != "sub") continue;
        AppendMenuW(m, MF_STRING | (t.selected && g_set.ccOn ? MF_CHECKED : 0),
                    ID_SUB_BASE + idx, TrackLabel(t).c_str());
        idx++;
    }
    if (idx == 0) AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"내장 자막 트랙 없음");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_MENU_SUB_FILE, L"자막 파일 불러오기…");
    return m;
}
static void HandleMenuCommand(int id) {
    if (id >= ID_SPEED_BASE && id < ID_SPEED_BASE + 7) {
        SetRate(kRates[id - ID_SPEED_BASE]);
        return;
    }
    if (id >= ID_AUDIO_BASE && id < ID_AUDIO_BASE + 100) {
        int want = id - ID_AUDIO_BASE, idx = 0;
        for (auto& t : g_tracks) {
            if (t.type != "audio") continue;
            if (idx++ == want) { SelectAudioTrack(t); return; }
        }
        return;
    }
    if (id >= ID_SUB_BASE && id < ID_SUB_BASE + 100) {
        int want = id - ID_SUB_BASE, idx = 0;
        for (auto& t : g_tracks) {
            if (t.type != "sub") continue;
            if (idx++ == want) { SelectSubTrack(t); return; }
        }
        return;
    }
    switch (id) {
    case ID_MENU_CC_TOGGLE: ToggleCc(); break;
    case ID_MENU_SUB_FILE: OpenSubtitleDialog(); break;
    case ID_MENU_PLAY: TogglePlay(); break;
    case ID_MENU_BACK: SeekRel(-g_set.skipSec); break;
    case ID_MENU_FWD: SeekRel(g_set.skipSec); break;
    case ID_MENU_PLAYLIST: TogglePlaylistWindow(); break;
    case ID_MENU_FULL: SetFullscreen(!g_fullscreen); break;
    case ID_MENU_SETTINGS: OpenSettingsDialog(); break;
    case ID_MENU_CAPTION:
        OpenCaptionSettingsUi(nullptr);
        break;
    case ID_MENU_CAPTION_TOGGLE:
        ToggleChromeCaption();
        break;
    }
}
static void ShowPopupMenu(HMENU menu, int x, int y) {
    g_menuOpen = true;
    g_barVisible = true;
    Layout();
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                             x, y, 0, g_main, nullptr);
    DestroyMenu(menu);
    g_menuOpen = false;
    g_lastMouseMs = NowMs();
    if (cmd) HandleMenuCommand(cmd);
    SetFocus(g_main);
}
static void ShowButtonMenu(HWND btn, HMENU menu) {
    RECT rc;
    GetWindowRect(btn, &rc);
    ShowPopupMenu(menu, rc.left, rc.top);
}
static void ShowContextMenu(int x, int y) {
    HMENU m = CreatePopupMenu();
    bool paused = g_mpv.GetFlag("pause", false);
    AppendMenuW(m, MF_STRING, ID_MENU_PLAY, paused ? L"재생\tSpace" : L"일시정지\tSpace");
    wchar_t back[64], fwd[64];
    swprintf(back, 64, L"-%d초\t←", g_set.skipSec);
    swprintf(fwd, 64, L"+%d초\t→", g_set.skipSec);
    AppendMenuW(m, MF_STRING, ID_MENU_BACK, back);
    AppendMenuW(m, MF_STRING, ID_MENU_FWD, fwd);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildSpeedMenu(), L"재생 속도");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildAudioMenu(), L"오디오 트랙");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildSubMenu(), L"내장 자막");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_MENU_PLAYLIST, L"재생목록");
    AppendMenuW(m, MF_STRING, ID_MENU_FULL, L"전체화면\tEnter");
    AppendMenuW(m, MF_STRING | (g_set.captionOn ? MF_CHECKED : 0),
                ID_MENU_CAPTION_TOGGLE, L"크롬 자막");
    AppendMenuW(m, MF_STRING, ID_MENU_CAPTION, L"크롬 자막 설정 열기");
    AppendMenuW(m, MF_STRING, ID_MENU_SETTINGS, L"설정…");
    ShowPopupMenu(m, x, y);
}

// ---------- playlist window (separate, docked, magnetic) ----------
static HWND g_playlistList = nullptr;
static int g_dockSide = 0;  // 0 detached, 1 right, 2 left
static bool g_playlistRefreshing = false;
static const int PLAYLIST_W = 280;

static void RefreshPlaylistUi() {
    if (!g_playlistList) return;
    g_playlistRefreshing = true;
    SendMessageW(g_playlistList, LB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < g_playlist.size(); i++) {
        std::wstring label = ((int)i == g_playIndex ? L"▶ " : L"    ") +
                             BaseName(g_playlist[i]);
        SendMessageW(g_playlistList, LB_ADDSTRING, 0, (LPARAM)label.c_str());
    }
    if (g_playIndex >= 0)
        SendMessageW(g_playlistList, LB_SETCURSEL, g_playIndex, 0);
    g_playlistRefreshing = false;
}
static void DockPlaylistToMain() {
    if (!g_playlistWnd || !g_main || g_fullscreen) return;
    RECT mr;
    GetWindowRect(g_main, &mr);
    HMONITOR mon = MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    int side = g_dockSide;
    if (side == 0) side = 1;
    int x = (side == 1) ? mr.right : mr.left - PLAYLIST_W;
    if (side == 1 && x + PLAYLIST_W > mi.rcWork.right &&
        mr.left - PLAYLIST_W >= mi.rcWork.left) {
        side = 2;
        x = mr.left - PLAYLIST_W;
    } else if (side == 2 && x < mi.rcWork.left &&
               mr.right + PLAYLIST_W <= mi.rcWork.right) {
        side = 1;
        x = mr.right;
    }
    x = std::clamp(x, (int)mi.rcWork.left, (int)mi.rcWork.right - PLAYLIST_W);
    g_dockSide = side;
    SetWindowPos(g_playlistWnd, nullptr, x, mr.top, PLAYLIST_W,
                 mr.bottom - mr.top, SWP_NOZORDER | SWP_NOACTIVATE);
}
static LRESULT CALLBACK PlaylistProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_playlistWnd = hwnd;
        HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);
        g_playlistList = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
            0, 0, 100, 100, hwnd, (HMENU)1, inst, nullptr);
        if (g_font) SendMessageW(g_playlistList, WM_SETFONT, (WPARAM)g_font, TRUE);
        DragAcceptFiles(hwnd, TRUE);
        RefreshPlaylistUi();
        return 0;
    }
    case WM_SIZE:
        if (g_playlistList) MoveWindow(g_playlistList, 0, 0, LOWORD(lp), HIWORD(lp), TRUE);
        return 0;
    case WM_MOVING: {
        // Magnetic snap to the main window's left/right edge (28px).
        RECT* r = (RECT*)lp;
        RECT mr;
        GetWindowRect(g_main, &mr);
        int w = r->right - r->left;
        if (std::abs(r->left - mr.right) <= 28) {
            r->left = mr.right; r->right = r->left + w; g_dockSide = 1;
        } else if (std::abs(r->right - mr.left) <= 28) {
            r->right = mr.left; r->left = r->right - w; g_dockSide = 2;
        } else {
            g_dockSide = 0;
        }
        if (g_dockSide && std::abs(r->top - mr.top) <= 28) {
            int h = r->bottom - r->top;
            r->top = mr.top; r->bottom = r->top + h;
        }
        return TRUE;
    }
    case WM_EXITSIZEMOVE:
        if (g_dockSide) DockPlaylistToMain();
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == 1 && HIWORD(wp) == LBN_SELCHANGE && !g_playlistRefreshing) {
            int sel = (int)SendMessageW(g_playlistList, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel != g_playIndex) LoadFileAt(sel);
            else if (sel >= 0 && sel == g_playIndex) { /* already playing */ }
        }
        return 0;
    case WM_DROPFILES: {
        HDROP drop = (HDROP)wp;
        UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        std::vector<std::wstring> files;
        for (UINT i = 0; i < n; i++) {
            wchar_t path[MAX_PATH];
            if (DragQueryFileW(drop, i, path, MAX_PATH)) files.push_back(path);
        }
        DragFinish(drop);
        if (!files.empty()) LoadFiles(files);
        return 0;
    }
    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);
        g_dockSide = 0;
        return 0;
    case WM_DESTROY:
        g_playlistWnd = nullptr;
        g_playlistList = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void TogglePlaylistWindow() {
    if (!g_playlistWnd) {
        HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(g_main, GWLP_HINSTANCE);
        g_playlistWnd = CreateWindowExW(WS_EX_TOOLWINDOW, L"EasyPlayerPlaylist",
            L"재생목록 - EasyPlayer",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME,
            0, 0, PLAYLIST_W, 480, g_main, nullptr, inst, nullptr);
        if (!g_playlistWnd) return;
        g_dockSide = 1;
        DockPlaylistToMain();
        ShowWindow(g_playlistWnd, SW_SHOW);
        RefreshPlaylistUi();
        return;
    }
    if (IsWindowVisible(g_playlistWnd) && g_dockSide != 0) {
        ShowWindow(g_playlistWnd, SW_HIDE);
        g_dockSide = 0;
    } else {
        g_dockSide = 1;
        DockPlaylistToMain();
        ShowWindow(g_playlistWnd, SW_SHOW);
        RefreshPlaylistUi();
    }
    SetFocus(g_main);
}

// ---------- settings dialog (Windows dialog style, confirm applies) ----------
enum {
    SID_ASSOC = 4001, SID_SKIP, SID_SOUND, SID_CAPTION_TOGGLE, SID_CAPTION,
    SID_UPDATE_CHECK, SID_UPDATE_INSTALL, SID_UPDATE_STATUS, SID_OK, SID_CANCEL
};
static HWND g_settingsWnd = nullptr;
static HWND g_setAssoc = nullptr, g_setSkip = nullptr, g_setSound = nullptr;
static HWND g_setCaptionToggle = nullptr, g_setCaption = nullptr;
static HWND g_setUpdateStatus = nullptr, g_setUpdateInstall = nullptr;
static std::atomic<bool> g_captionOpening{false};
static bool g_settingsDone = false;

static std::wstring UpdateStatusText() {
    std::lock_guard<std::mutex> lk(g_updateMutex);
    std::wstring s = L"현재 버전 v" + std::wstring(kAppVersion);
    if (g_update.state == "checking") s += L" / 업데이트 확인 중…";
    else if (g_update.state == "uptodate") s += L" / 최신 버전입니다";
    else if (g_update.state == "available")
        s += L" / 새 버전 v" + g_update.latest + L" 사용 가능";
    else if (g_update.state == "downloading") {
        long long pct = g_update.total > 0 ? g_update.downloaded * 100 / g_update.total : 0;
        s += L" / 다운로드 중 " + std::to_wstring(pct) + L"%";
    }
    else if (g_update.state == "installing") s += L" / 설치 프로그램 실행 중…";
    else if (g_update.state == "ready") s += L" / 업데이트 준비 완료";
    else if (g_update.state == "error") s += L" / " + Utf8ToWide(g_update.error);
    return s;
}
static void RefreshSettingsUpdate() {
    if (g_setUpdateStatus) SetWindowTextW(g_setUpdateStatus, UpdateStatusText().c_str());
    if (g_setUpdateInstall) {
        std::lock_guard<std::mutex> lk(g_updateMutex);
        EnableWindow(g_setUpdateInstall, g_update.state == "available" && !g_update.busy);
        if (g_update.state == "available")
            SetWindowTextW(g_setUpdateInstall,
                           (L"v" + g_update.latest + L"로 업데이트").c_str());
        else
            SetWindowTextW(g_setUpdateInstall, L"업데이트");
    }
}
static void OpenCaptionSettingsUi(HWND owner) {
    if (g_captionOpening.exchange(true)) return;
    // Show the Chrome window as a normal window so the user sees the
    // page; when the settings tab closes it returns to ghost-hidden.
    g_captionSettingsOpen = true;
    ApplyChromeWindowMode();
    if (g_setCaption) {
        SetWindowTextW(g_setCaption, L"크롬 자막 설정 여는 중…");
        EnableWindow(g_setCaption, FALSE);
    }
    std::thread([owner]() {
        bool ok = OpenCaptionSettings();
        if (owner) PostMessageW(owner, WM_APP_CAPTION_DONE, ok ? 1 : 0, 0);
        if (ok) {
            ApplyChromeWindowMode();  // in case Chrome was relaunched
            for (int i = 0; i < 300 && g_running; i++) {
                Sleep(2000);
                if (!CaptionSettingsTabOpen()) break;
            }
        }
        g_captionSettingsOpen = false;
        if (g_main) PostMessageW(g_main, WM_APP_REAPPLY_CHROME, 0, 0);
    }).detach();
}

static LRESULT CALLBACK SettingsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_settingsWnd = hwnd;
        HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);
        auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style,
                      int x, int y, int w, int h, int id) {
            HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                                     x, y, w, h, hwnd, (HMENU)(intptr_t)id, inst, nullptr);
            if (g_font) SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
            return c;
        };
        // 재생 group
        mk(L"BUTTON", L"재생", BS_GROUPBOX, 12, 10, 436, 86, 0);
        mk(L"STATIC", L"스킵 간격:", 0, 28, 38, 90, 20, 0);
        g_setSkip = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 130, 34, 120, 120, SID_SKIP);
        SendMessageW(g_setSkip, CB_ADDSTRING, 0, (LPARAM)L"5초");
        SendMessageW(g_setSkip, CB_ADDSTRING, 0, (LPARAM)L"10초");
        SendMessageW(g_setSkip, CB_ADDSTRING, 0, (LPARAM)L"30초");
        SendMessageW(g_setSkip, CB_SETCURSEL,
                     g_set.skipSec == 5 ? 0 : (g_set.skipSec == 30 ? 2 : 1), 0);
        mk(L"STATIC", L"소리 출력:", 0, 28, 70, 90, 20, 0);
        g_setSound = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 130, 66, 300, 120, SID_SOUND);
        SendMessageW(g_setSound, CB_ADDSTRING, 0, (LPARAM)L"크롬에서 소리 (자막이 확실히 들음)");
        SendMessageW(g_setSound, CB_ADDSTRING, 0, (LPARAM)L"플레이어에서 소리 (크롬 음소거)");
        SendMessageW(g_setSound, CB_SETCURSEL, g_set.soundOutput, 0);
        // 자막 group
        mk(L"BUTTON", L"크롬 실시간 자막", BS_GROUPBOX, 12, 106, 436, 92, 0);
        mk(L"STATIC", L"메인 바 '번역' 버튼이나 아래 체크로 켜고 끕니다. 언어는 크롬 설정에서 바꿉니다.",
           0, 28, 130, 404, 20, 0);
        g_setCaptionToggle = mk(L"BUTTON", L"크롬 실시간 자막 켜기",
            BS_AUTOCHECKBOX | WS_TABSTOP, 28, 158, 200, 22, SID_CAPTION_TOGGLE);
        SendMessageW(g_setCaptionToggle, BM_SETCHECK,
                     g_set.captionOn ? BST_CHECKED : BST_UNCHECKED, 0);
        g_setCaption = mk(L"BUTTON", L"크롬 자막 설정 열기", BS_PUSHBUTTON | WS_TABSTOP,
                          236, 154, 184, 28, SID_CAPTION);
        // 시스템 group
        mk(L"BUTTON", L"시스템", BS_GROUPBOX, 12, 208, 436, 58, 0);
        g_setAssoc = mk(L"BUTTON",
            L"영상 파일 연결 프로그램 목록에 EasyPlayer 등록 (기본 꺼짐)",
            BS_AUTOCHECKBOX | WS_TABSTOP, 28, 232, 404, 22, SID_ASSOC);
        SendMessageW(g_setAssoc, BM_SETCHECK,
                     g_set.fileAssoc == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
        // 업데이트 group
        mk(L"BUTTON", L"업데이트", BS_GROUPBOX, 12, 276, 436, 84, 0);
        g_setUpdateStatus = mk(L"STATIC", L"", 0, 28, 300, 404, 20, 0);
        mk(L"BUTTON", L"업데이트 확인", BS_PUSHBUTTON | WS_TABSTOP,
           28, 324, 130, 28, SID_UPDATE_CHECK);
        g_setUpdateInstall = mk(L"BUTTON", L"업데이트", BS_PUSHBUTTON | WS_TABSTOP,
                                166, 324, 170, 28, SID_UPDATE_INSTALL);
        // 확인/취소
        mk(L"BUTTON", L"확인", BS_DEFPUSHBUTTON | WS_TABSTOP, 276, 372, 84, 30, SID_OK);
        mk(L"BUTTON", L"취소", BS_PUSHBUTTON | WS_TABSTOP, 364, 372, 84, 30, SID_CANCEL);
        SetTimer(hwnd, 1, 500, nullptr);
        RefreshSettingsUpdate();
        return 0;
    }
    case WM_TIMER:
        RefreshSettingsUpdate();
        return 0;
    case WM_APP_CAPTION_DONE: {
        g_captionOpening = false;
        if (g_setCaption) {
            SetWindowTextW(g_setCaption, L"크롬 자막 설정 열기");
            EnableWindow(g_setCaption, TRUE);
        }
        if (!wp) {
            MessageBoxW(hwnd,
                        L"자막 설정 페이지를 열지 못했습니다.\n"
                        L"크롬 음성 창이 떠 있는지 확인하고 다시 눌러주세요.",
                        L"EasyPlayer", MB_OK | MB_ICONWARNING);
        }
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == SID_CAPTION) {
            OpenCaptionSettingsUi(hwnd);
        } else if (id == SID_UPDATE_CHECK) {
            StartUpdateCheck();
        } else if (id == SID_UPDATE_INSTALL) {
            StartUpdateInstall();
        } else if (id == SID_OK) {
            int skipSel = (int)SendMessageW(g_setSkip, CB_GETCURSEL, 0, 0);
            g_set.skipSec = skipSel == 0 ? 5 : (skipSel == 2 ? 30 : 10);
            g_set.soundOutput = (int)SendMessageW(g_setSound, CB_GETCURSEL, 0, 0);
            bool assoc = SendMessageW(g_setAssoc, BM_GETCHECK, 0, 0) == BST_CHECKED;
            bool cap = SendMessageW(g_setCaptionToggle, BM_GETCHECK, 0, 0) == BST_CHECKED;
            g_set.fileAssoc = assoc ? 1 : 0;
            SaveSettings();
            if (assoc) RegisterFileAssoc();
            else UnregisterFileAssoc();
            ApplyVolume();
            if (cap != g_set.captionOn) SetChromeCaption(cap);
            g_settingsDone = true;
            DestroyWindow(hwnd);
        } else if (id == SID_CANCEL) {
            g_settingsDone = true;
            DestroyWindow(hwnd);
        }
        return 0;
    }
    case WM_CLOSE:
        g_settingsDone = true;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        g_settingsWnd = nullptr;
        g_setAssoc = g_setSkip = g_setSound = g_setCaptionToggle = nullptr;
        g_setCaption = g_setUpdateStatus = g_setUpdateInstall = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void OpenSettingsDialog() {
    if (g_settingsOpen || !g_main) return;
    g_settingsOpen = true;
    g_settingsDone = false;
    HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(g_main, GWLP_HINSTANCE);
    RECT mr;
    GetWindowRect(g_main, &mr);
    int w = 476, h = 446;
    int x = mr.left + ((mr.right - mr.left) - w) / 2;
    int y = mr.top + ((mr.bottom - mr.top) - h) / 2;
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"EasyPlayerSettings",
        L"EasyPlayer 설정",
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        x, y, w, h, g_main, nullptr, inst, nullptr);
    if (!dlg) { g_settingsOpen = false; return; }
    EnableWindow(g_main, FALSE);
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);
    MSG msg;
    while (!g_settingsDone && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    EnableWindow(g_main, TRUE);
    SetForegroundWindow(g_main);
    SetFocus(g_main);
    g_settingsOpen = false;
    g_lastMouseMs = NowMs();
    Layout();
}

// ---------- main window ----------
static void RefreshUi() {
    double pos = g_mpv.GetDouble("time-pos", 0);
    double dur = g_mpv.GetDouble("duration", 0);
    bool paused = g_mpv.GetFlag("pause", false);
    if (g_btnPlay) SetWindowTextW(g_btnPlay, paused ? L"▶" : L"⏸");
    if (g_btnSpeed) {
        wchar_t b[32];
        swprintf(b, 32, L"%.2gx", g_rate);
        SetWindowTextW(g_btnSpeed, b);
    }
    if (g_btnCc) {
        // CC state is visible: bracketed when on.
        SetWindowTextW(g_btnCc, g_set.ccOn ? L"[CC]" : L"CC");
    }
    if (g_btnMute) SetWindowTextW(g_btnMute, g_set.muted ? L"🔇" : L"🔊");
    if (g_btnCaption) InvalidateRect(g_btnCaption, nullptr, TRUE);
    if (g_time) {
        std::string t = FmtTime(pos) + " / " + FmtTime(dur);
        SetWindowTextW(g_time, Utf8ToWide(t).c_str());
    }
    if (g_seek && !g_seekDragging && dur > 0) {
        SendMessageW(g_seek, TBM_SETPOS, TRUE, (LPARAM)(pos / dur * 1000.0));
    }
    if (g_vol) SendMessageW(g_vol, TBM_SETPOS, TRUE, (LPARAM)(g_set.volume * 100));
    if (g_status) {
        bool hasFile, connected, chromePaused;
        double chromePos; int corrections;
        std::string cerr, cvis;
        {
            std::lock_guard<std::mutex> lk(g_st.mu);
            hasFile = g_st.hasFile; connected = g_st.chromeConnected;
            chromePos = g_st.chromePos; chromePaused = g_st.chromePaused;
            corrections = g_st.corrections; cerr = g_st.chromeErr;
            cvis = g_st.chromeVis;
        }
        std::wstring s;
        if (!hasFile) {
            s = L"파일을 열어주세요 (열기 버튼 / 드래그&드롭). 음성만 크롬으로 보내 실시간 자막을 받습니다.";
        } else {
            char b[256];
            snprintf(b, sizeof b, "영상 %.1f초 / 크롬 음성 %.1f초 / 차이 %+.2f초 / 보정 %d회",
                     pos, chromePos, chromePos - pos, corrections);
            s = Utf8ToWide(b);
            s += connected ? (chromePaused ? L" / 크롬 일시정지" : L" / 크롬 재생 중")
                           : L" / 크롬 연결 안 됨";
            s += g_set.captionOn ? L" / 크롬 자막 켜짐" : L" / 크롬 자막 꺼짐";
            s += ChromeMuted() ? L" / 플레이어 소리" : L" / 크롬 소리";
            if (!cvis.empty() && cvis != "visible")
                s += L" / 크롬 창 " + Utf8ToWide(cvis);
            if (!cerr.empty()) s += L" / " + Utf8ToWide(cerr);
        }
        if (!g_statusNote.empty() && NowMs() - g_statusNoteMs < 8000)
            s += L" / " + g_statusNote;
        SetWindowTextW(g_status, s.c_str());
    }
    Layout();  // update button visibility may have changed
}

// Mouse handling over the video area. mpv renders into a child window
// of g_video, so that child (and g_video itself) are subclassed.
// Clicks never pause; drag moves the window; double-click toggles
// fullscreen; right-click opens the program menu; wheel is volume.
static std::map<HWND, WNDPROC> g_subclassed;
static POINT g_dragStart{};
static bool g_dragDown = false;
static bool g_dragMoved = false;
static long long g_lastClickMs = 0;
static LRESULT CALLBACK VideoProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC orig = nullptr;
    auto it = g_subclassed.find(hwnd);
    if (it != g_subclassed.end()) orig = it->second;
    switch (msg) {
    case WM_MOUSEMOVE: {
        if (g_dragDown && !g_fullscreen && !IsZoomed(g_main)) {
            POINT pt;
            GetCursorPos(&pt);
            if (!g_dragMoved &&
                (std::abs(pt.x - g_dragStart.x) > 5 || std::abs(pt.y - g_dragStart.y) > 5)) {
                g_dragMoved = true;
                g_dragDown = false;
                ReleaseCapture();
                SendMessageW(g_main, WM_NCLBUTTONDOWN, HTCAPTION,
                             MAKELPARAM(pt.x, pt.y));
                return 0;
            }
        }
        return SendMessageW(g_main, WM_MOUSEMOVE, wp, lp);
    }
    case WM_MOUSEWHEEL:
        return SendMessageW(g_main, WM_MOUSEWHEEL, wp, lp);
    case WM_LBUTTONDOWN: {
        SetFocus(g_main);
        long long now = NowMs();
        if (now - g_lastClickMs < 400) {
            g_lastClickMs = 0;
            g_dragDown = false;
            PostMessageW(g_main, WM_COMMAND, ID_FULL, 0);
            return 0;
        }
        g_lastClickMs = now;
        g_dragDown = true;
        g_dragMoved = false;
        GetCursorPos(&g_dragStart);
        SetCapture(hwnd);
        return 0;
    }
    case WM_LBUTTONUP:
        g_dragDown = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        return 0;
    case WM_LBUTTONDBLCLK:
        PostMessageW(g_main, WM_COMMAND, ID_FULL, 0);
        return 0;
    case WM_RBUTTONUP: {
        POINT pt;
        GetCursorPos(&pt);
        PostMessageW(g_main, WM_APP_CONTEXT, 0, MAKELPARAM(pt.x, pt.y));
        return 0;
    }
    case WM_RBUTTONDOWN:
        SetFocus(g_main);
        return 0;
    }
    return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp)
                : DefWindowProcW(hwnd, msg, wp, lp);
}
static void SubclassVideoChildren() {
    if (!g_video) return;
    if (!g_subclassed.count(g_video)) {
        g_subclassed[g_video] =
            (WNDPROC)SetWindowLongPtrW(g_video, GWLP_WNDPROC, (LONG_PTR)VideoProc);
    }
    EnumChildWindows(g_video, [](HWND c, LPARAM) -> BOOL {
        if (!g_subclassed.count(c)) {
            g_subclassed[c] =
                (WNDPROC)SetWindowLongPtrW(c, GWLP_WNDPROC, (LONG_PTR)VideoProc);
        }
        return TRUE;
    }, 0);
}

static void AddTooltip(HWND ctl, const wchar_t* text) {
    if (!g_tooltip || !ctl) return;
    TOOLINFOW ti{};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = g_main;
    ti.uId = (UINT_PTR)ctl;
    ti.lpszText = (LPWSTR)text;
    SendMessageW(g_tooltip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
}

static LRESULT CALLBACK MainProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_main = hwnd;
        HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);
        g_font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                             DEFAULT_PITCH, L"Malgun Gothic");
        g_iconFont = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                                 DEFAULT_PITCH, L"Segoe UI Symbol");
        g_video = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_BLACKRECT,
                                  0, 0, 100, 100, hwnd, nullptr, inst, nullptr);
        g_tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                                    WS_POPUP | TTS_ALWAYSTIP, 0, 0, 0, 0,
                                    hwnd, nullptr, inst, nullptr);
        auto mkBtn = [&](int id, const wchar_t* text, const wchar_t* tip,
                         bool icon = true, DWORD extraStyle = 0) {
            HWND b = CreateWindowExW(0, L"BUTTON", text,
                                     WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | extraStyle,
                                     0, 0, 10, 10, hwnd, (HMENU)(intptr_t)id, inst, nullptr);
            SendMessageW(b, WM_SETFONT, (WPARAM)(icon ? g_iconFont : g_font), TRUE);
            AddTooltip(b, tip);
            return b;
        };
        mkBtn(ID_OPEN, L"📂", L"파일 열기 (O)");
        g_btnPlay = mkBtn(ID_PLAY, L"▶", L"재생/일시정지 (Space)");
        mkBtn(ID_BACK, L"↺", L"뒤로 스킵 (←)");
        mkBtn(ID_FWD, L"↻", L"앞으로 스킵 (→)");
        g_btnSpeed = mkBtn(ID_SPEED, L"1.0x", L"재생 속도", false);
        mkBtn(ID_AUDIO, L"🎵", L"오디오 트랙");
        g_btnCc = mkBtn(ID_CC, L"CC", L"내장 자막 (CC)", false);
        mkBtn(ID_PLAYLIST, L"☰", L"재생목록");
        g_btnMute = mkBtn(ID_MUTE, L"🔊", L"음소거");
        g_btnUpdate = mkBtn(ID_UPDATE, L"⬆", L"새 버전 있음 — 업데이트");
        ShowWindow(g_btnUpdate, SW_HIDE);
        // Chrome live caption on/off. Owner-drawn: blue = on, gray = off.
        // (CC next to it is the embedded subtitle track, a different thing.)
        g_btnCaption = mkBtn(ID_CAPTION_TOGGLE, L"번역", L"크롬 자막 켜기/끄기",
                             false, BS_OWNERDRAW);
        mkBtn(ID_FULL, L"⛶", L"전체화면 (Enter/F)");
        mkBtn(ID_SETTINGS, L"⚙", L"설정");
        g_seek = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ,
                                 0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_SEEK, inst, nullptr);
        SendMessageW(g_seek, TBM_SETRANGE, TRUE, MAKELPARAM(0, 1000));
        g_vol = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ,
                                0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_VOL, inst, nullptr);
        SendMessageW(g_vol, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        SendMessageW(g_vol, TBM_SETPOS, TRUE, (LPARAM)(g_set.volume * 100));
        AddTooltip(g_vol, L"볼륨 (마우스 휠)");
        g_time = CreateWindowExW(0, L"STATIC", L"0:00 / 0:00", WS_CHILD | WS_VISIBLE,
                                 0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_TIME, inst, nullptr);
        g_status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
                                   0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_STATUS, inst, nullptr);
        SendMessageW(g_time, WM_SETFONT, (WPARAM)g_font, TRUE);
        SendMessageW(g_status, WM_SETFONT, (WPARAM)g_font, TRUE);
        DragAcceptFiles(hwnd, TRUE);
        SetTimer(hwnd, 1, 500, nullptr);
        Layout();
        return 0;
    }
    case WM_SIZE:
        Layout();
        if (g_playlistWnd && IsWindowVisible(g_playlistWnd) && g_dockSide &&
            !g_fullscreen && !IsZoomed(hwnd) && !IsIconic(hwnd))
            DockPlaylistToMain();
        return 0;
    case WM_MOVE:
        if (g_playlistWnd && IsWindowVisible(g_playlistWnd) && g_dockSide &&
            !g_fullscreen && !IsZoomed(hwnd) && !IsIconic(hwnd))
            DockPlaylistToMain();
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mmi = (MINMAXINFO*)lp;
        mmi->ptMinTrackSize.x = 900;
        mmi->ptMinTrackSize.y = 540;
        return 0;
    }
    case WM_TIMER: {
        SyncTick();
        SubclassVideoChildren();
        EnsureChromeGhost();
        RefreshUi();
        if (g_fullscreen && g_barVisible && !g_menuOpen && !g_settingsOpen &&
            !g_mpv.GetFlag("pause", false) && NowMs() - g_lastMouseMs > 2500) {
            POINT pt; GetCursorPos(&pt);
            RECT rc; GetWindowRect(hwnd, &rc);
            if (pt.y < rc.bottom - BAR_H) {
                g_barVisible = false;
                SetCursorHidden(true);
                Layout();
            }
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        g_lastMouseMs = NowMs();
        if (g_fullscreen && !g_barVisible) {
            g_barVisible = true;
            SetCursorHidden(false);
            Layout();
        }
        return 0;
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        g_set.volume = std::clamp(g_set.volume + (delta > 0 ? 0.05 : -0.05), 0.0, 1.0);
        if (g_set.volume > 0) g_set.muted = false;
        SaveSettings();
        ApplyVolume();
        RefreshUi();
        return 0;
    }
    case WM_DRAWITEM: {
        auto* dis = (DRAWITEMSTRUCT*)lp;
        if (dis->CtlID == ID_CAPTION_TOGGLE) {
            bool on = g_set.captionOn;
            HBRUSH bg = CreateSolidBrush(on ? RGB(0, 119, 182) : RGB(70, 76, 84));
            FillRect(dis->hDC, &dis->rcItem, bg);
            DeleteObject(bg);
            SetBkMode(dis->hDC, TRANSPARENT);
            SetTextColor(dis->hDC, on ? RGB(255, 255, 255) : RGB(200, 205, 212));
            SelectObject(dis->hDC, g_font);
            DrawTextW(dis->hDC, L"번역", -1, &dis->rcItem,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (dis->itemState & ODS_FOCUS) DrawFocusRect(dis->hDC, &dis->rcItem);
            return TRUE;
        }
        return FALSE;
    }
    case WM_APP_CAPTION_TOGGLE_DONE: {
        bool want = lp != 0;
        if (wp && want && g_set.captionOn) {
            // Pref is back on, but Live Caption does not re-attach to
            // the already-playing audio element (measured 2026-12-21:
            // pref+translate true, still no bubble). Restart the
            // Chrome audio stream shortly (SyncTick) at the current
            // position. Rapid off/on toggling just reschedules; a
            // final off state skips the restart in SyncTick.
            g_captionRestartDueMs = NowMs() + 700;
        }
        if (!wp && g_set.captionOn == want) {
            // CDP toggle failed: revert so the button tells the truth.
            g_set.captionOn = !want;
            SaveSettings();
            g_statusNote = want ? L"크롬 자막을 켜지 못했습니다 (크롬 자막 설정에서 직접 바꿔주세요)"
                                : L"크롬 자막을 끄지 못했습니다 (크롬 자막 설정에서 직접 바꿔주세요)";
            g_statusNoteMs = NowMs();
        }
        RefreshUi();
        return 0;
    }
    case WM_APP_UPDATE:
        RefreshUi();
        RefreshSettingsUpdate();
        return 0;
    case WM_APP_REAPPLY_CHROME:
        ApplyChromeWindowMode();
        return 0;
    case WM_APP_OPEN_FILES: {
        auto* files = (std::vector<std::wstring>*)lp;
        if (files && !files->empty()) {
            LoadFiles(*files);
            SetForegroundWindow(hwnd);
        }
        delete files;
        return 0;
    }
    case WM_APP_CONTEXT:
        ShowContextMenu(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        return 0;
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
            g_set.volume = (double)p / 100.0;
            if (g_set.volume > 0) g_set.muted = false;
            SaveSettings();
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
        case ID_BACK: SeekRel(-g_set.skipSec); break;
        case ID_FWD: SeekRel(g_set.skipSec); break;
        case ID_SPEED: ShowButtonMenu(g_btnSpeed, BuildSpeedMenu()); return 0;
        case ID_AUDIO: ShowButtonMenu(GetDlgItem(hwnd, ID_AUDIO), BuildAudioMenu()); return 0;
        case ID_CC: ShowButtonMenu(g_btnCc, BuildSubMenu()); return 0;
        case ID_PLAYLIST: TogglePlaylistWindow(); break;
        case ID_MUTE:
            g_set.muted = !g_set.muted;
            SaveSettings();
            ApplyVolume();
            break;
        case ID_UPDATE: OpenSettingsDialog(); return 0;
        case ID_CAPTION_TOGGLE:
            ToggleChromeCaption();
            break;
        case ID_FULL: SetFullscreen(!g_fullscreen); break;
        case ID_SETTINGS: OpenSettingsDialog(); return 0;
        default: HandleMenuCommand(id); break;
        }
        RefreshUi();
        SetFocus(hwnd);  // keep space/arrows for playback, not button re-trigger
        return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        if (g_settingsOpen) return DefWindowProcW(hwnd, msg, wp, lp);
        switch (wp) {
        case VK_SPACE: TogglePlay(); return 0;
        case VK_LEFT: SeekRel(-g_set.skipSec); return 0;
        case VK_RIGHT: SeekRel(g_set.skipSec); return 0;
        case VK_RETURN:
        case 'F':
        case VK_F11: SetFullscreen(!g_fullscreen); return 0;
        case VK_ESCAPE: if (g_fullscreen) SetFullscreen(false); return 0;
        case 'O': OpenDialog(); return 0;
        case 'M':
            g_set.muted = !g_set.muted;
            SaveSettings();
            ApplyVolume();
            RefreshUi();
            return 0;
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        POINT pt;
        GetCursorPos(&pt);
        ShowContextMenu(pt.x, pt.y);
        return 0;
    }
    case WM_DROPFILES: {
        HDROP drop = (HDROP)wp;
        UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        std::vector<std::wstring> files;
        for (UINT i = 0; i < n; i++) {
            wchar_t path[MAX_PATH];
            if (DragQueryFileW(drop, i, path, MAX_PATH)) files.push_back(path);
        }
        DragFinish(drop);
        if (!files.empty()) LoadFiles(files);
        return 0;
    }
    case WM_DESTROY: {
        g_running = false;
        SetCursorHidden(false);
        SaveSettings();
        BroadcastCmd("{\"cmd\":\"pause\"}");
        HWND chrome = FindChromeWindow();
        if (chrome) PostMessageW(chrome, WM_CLOSE, 0, 0);
        DeleteFileW(InstancePath().c_str());
        g_mpv.Shutdown();
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------- selftest (no GUI) ----------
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
    g_selfTest = true;
    std::string log;
    auto check = [&](const char* name, bool ok, const std::string& detail = "") {
        log += std::string(ok ? "PASS " : "FAIL ") + name +
               (detail.empty() ? "" : " - " + detail) + "\n";
        return ok;
    };
    bool all = true;
    all &= check("version is 2.0.4", std::wstring(kAppVersion) == L"2.0.4",
                 WideToUtf8(kAppVersion));
    // settings roundtrip on a temp file (user settings untouched)
    {
        g_settingsPathOverride = L"D:\\tmp\\easyplayer_selftest_settings.ini";
        DeleteFileW(g_settingsPathOverride.c_str());
        g_set.volume = 0.42; g_set.skipSec = 30; g_set.captionOn = false;
        g_set.soundOutput = 1; g_set.ccOn = false; g_set.fileAssoc = 0;
        SaveSettings();
        g_set = Settings();
        LoadSettings();
        all &= check("settings save/load roundtrip",
                     std::fabs(g_set.volume - 0.42) < 0.01 && g_set.skipSec == 30 &&
                     !g_set.captionOn && g_set.soundOutput == 1 &&
                     !g_set.ccOn && g_set.fileAssoc == 0);
        all &= check("caption pref parse",
                     ParseCaptionPref("{\"live_caption_enabled\":true}") == 1 &&
                     ParseCaptionPref("{\"live_caption_enabled\": false}") == 0 &&
                     ParseCaptionPref("{}") == -1);
        // restore production defaults for the rest of the test
        g_set = Settings();
        g_settingsPathOverride.clear();
        DeleteFileW(L"D:\\tmp\\easyplayer_selftest_settings.ini");
    }
    // same-name subtitle finder
    {
        std::wstring dir = L"D:\\tmp\\easyplayer_selftest_sub";
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        auto touch = [&](const std::wstring& p) {
            HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        };
        touch(dir + L"\\movie.mkv");
        touch(dir + L"\\movie.en.srt");
        touch(dir + L"\\movie.ko.srt");
        touch(dir + L"\\other.srt");
        std::wstring found = FindSameNameSubtitle(dir + L"\\movie.mkv");
        all &= check("same-name subtitle (ko preferred)",
                     found == dir + L"\\movie.ko.srt", WideToUtf8(found));
        touch(dir + L"\\movie.srt");
        found = FindSameNameSubtitle(dir + L"\\movie.mkv");
        all &= check("same-name subtitle (exact wins)",
                     found == dir + L"\\movie.srt", WideToUtf8(found));
        for (auto n : {L"movie.mkv", L"movie.en.srt", L"movie.ko.srt",
                       L"movie.srt", L"other.srt"})
            DeleteFileW((dir + L"\\" + n).c_str());
        RemoveDirectoryW(dir.c_str());
    }

    std::wstring err;
    all &= check("libmpv load", g_mpv.LoadDll(err), WideToUtf8(err));
    if (g_mpv.dll) {
        all &= check("mpv init (vo=null)", g_mpv.Init(nullptr, true, err), WideToUtf8(err));
    }
    bool serverOk = StartServer();
    all &= check("http server start", serverOk, "port=" + std::to_string(g_port));

    if (g_mpv.h && !file.empty()) {
        LoadFiles({file});
        double dur = 0;
        for (int i = 0; i < 50 && dur <= 0; i++) {
            Sleep(200);
            dur = g_mpv.GetDouble("duration", 0);
            SyncTick();
        }
        char b[256];
        snprintf(b, sizeof b, "duration=%.2f", dur);
        all &= check("mpv loadfile + duration", dur > 0, b);
        RefreshTracks();
        int audioTracks = 0, subTracks = 0;
        for (auto& t : g_tracks) {
            if (t.type == "audio") audioTracks++;
            if (t.type == "sub") subTracks++;
        }
        snprintf(b, sizeof b, "tracks=%zu audio=%d sub=%d",
                 g_tracks.size(), audioTracks, subTracks);
        all &= check("track list readable", !g_tracks.empty() && audioTracks >= 1, b);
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
        SetRate(1.5);
        all &= check("speed set", std::fabs(g_mpv.GetDouble("speed", 1) - 1.5) < 0.01);
        SetRate(1.0);
    }

    {
        std::string r = HttpRequest("GET /audio-page?token=" + g_token +
            " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", 65536, true);
        all &= check("audio page 200 + title",
                     r.find("200") != std::string::npos &&
                     r.find("EasyPlayer") != std::string::npos);
        std::string r403 = HttpRequest("GET /audio-page?token=wrong"
            " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", 4096, true);
        all &= check("bad token rejected", r403.find("403") != std::string::npos);
    }
    {
        std::string body = "{\"pos\":3.25,\"paused\":false,\"loaded\":true,\"vis\":\"visible\"}";
        std::string req = "POST /report?token=" + g_token +
            " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        HttpRequest(req, 4096, true);
        std::string st = HttpRequest("GET /state?token=" + g_token +
            " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", 8192, true);
        all &= check("report/state roundtrip",
                     st.find("\"chromePos\":3.250") != std::string::npos &&
                     st.find("\"version\":\"2.0.4\"") != std::string::npos &&
                     st.find("\"chromeVis\":\"visible\"") != std::string::npos &&
                     st.find("\"captionOn\":true") != std::string::npos);
    }
    // single-instance /open forwarding (selftest records the playlist)
    {
        std::string body = "[\"D:\\\\tmp\\\\a.mkv\",\"D:\\\\tmp\\\\b.mkv\"]";
        std::string req = "POST /open?token=" + g_token +
            " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        std::string r = HttpRequest(req, 4096, true);
        all &= check("single-instance /open forwards files",
                     r.find("200") != std::string::npos && g_playlist.size() == 2 &&
                     g_playIndex == 0,
                     "playlist=" + std::to_string(g_playlist.size()));
    }
    if (!file.empty()) {
        // restore the real file for the audio stream check
        LoadFiles({file});
        Sleep(300);
        std::string r = HttpRequest("GET /audio?token=" + g_token +
            "&start=0 HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
            262144, false);
        size_t he = r.find("\r\n\r\n");
        bool ok = false;
        std::string detail;
        if (he != std::string::npos && r.size() > he + 100) {
            const unsigned char* p = (const unsigned char*)r.data() + he + 4;
            ok = (p[0] == 'I' && p[1] == 'D' && p[2] == '3') ||
                 (p[0] == 0xFF && (p[1] & 0xE0) == 0xE0);
            char b[128];
            snprintf(b, sizeof b, "bytes=%zu first=%02x %02x %02x",
                     r.size() - he - 4, p[0], p[1], p[2]);
            detail = b;
        }
        all &= check("audio stream mp3 (ffmpeg loudnorm)", ok, detail);
    }
    {
        // Caption re-enable restart: due time is consumed by SyncTick
        // and skipped when captions were toggled back off meanwhile.
        g_pendingStart = false;  // handshake already covered above
        g_set.captionOn = false;
        g_captionRestartDueMs = 1;
        SyncTick();
        bool skipped = g_captionRestartDueMs == 0;
        g_set.captionOn = true;
        g_captionRestartDueMs = 1;
        SyncTick();
        all &= check("caption re-enable stream restart scheduling",
                     skipped && g_captionRestartDueMs == 0);
    }
    // update check against a fake local manifest
    {
        wchar_t url[256];
        swprintf(url, 256, L"http://127.0.0.1:%d/fake-versions.json?v=9.9.9", g_port);
        AiOpenUpdater::ProgramUpdateInfo info;
        auto st = CheckUpdateSync(url, L"2.0.4", info);
        all &= check("update check detects newer (fake manifest)",
                     st == AiOpenUpdater::CheckStatus::UpdateAvailable &&
                     info.version == L"9.9.9",
                     WideToUtf8(info.version));
        swprintf(url, 256, L"http://127.0.0.1:%d/fake-versions.json?v=2.0.4", g_port);
        st = CheckUpdateSync(url, L"2.0.4", info);
        all &= check("update check up-to-date (fake manifest)",
                     st == AiOpenUpdater::CheckStatus::UpToDate);
        // hash mismatch must refuse (fake setup bytes, zero hash)
        swprintf(url, 256, L"http://127.0.0.1:%d/fake-versions.json?v=9.9.9", g_port);
        CheckUpdateSync(url, L"2.0.4", info);
        std::wstring tempFile;
        int r = DownloadAndVerifyUpdate(info, tempFile);
        all &= check("update hash mismatch refused + file deleted",
                     r == 2 && !FileExists(tempFile));
    }

    log += all ? "SELFTEST OK\n" : "SELFTEST FAILED\n";
    for (const std::wstring& p : {ExeDir() + L"\\selftest.log",
                                  std::wstring(L"D:\\tmp\\easyplayer_selftest.log")}) {
        HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            WriteFile(f, log.data(), (DWORD)log.size(), &w, nullptr);
            CloseHandle(f);
        }
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        DWORD w = 0;
        WriteConsoleA(GetStdHandle(STD_OUTPUT_HANDLE), log.c_str(),
                      (DWORD)log.size(), &w, nullptr);
    }
    g_running = false;
    g_mpv.Shutdown();
    return all ? 0 : 1;
}

// ---------- entry ----------
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR cmdLine, int showCmd) {
    std::wstring cmd = cmdLine ? cmdLine : L"";
    // easyinstall calls "<exe> --register" during install. File
    // association must NOT be registered then (user decision): no-op.
    if (cmd.find(L"--register") != std::wstring::npos) return 0;
    LoadSettings();
    if (cmd.find(L"--unregister") != std::wstring::npos) {
        UnregisterFileAssoc();
        g_set.fileAssoc = -1;
        SaveSettings();
        return 0;
    }
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> files;
    bool selftest = false;
    std::wstring selftestFile;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--selftest") {
            selftest = true;
            if (i + 1 < argc && argv[i + 1][0] != L'-') selftestFile = argv[++i];
        } else if (a.rfind(L"--", 0) == 0) {
            // unknown switches ignored (installer --update handled by installer)
        } else {
            files.push_back(a);
        }
    }
    if (selftest) return RunSelfTest(selftestFile);

    // Single instance: forward files to the running player.
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"EasyPlayerSingleInstanceMutex");
    bool alreadyRunning = GetLastError() == ERROR_ALREADY_EXISTS;
    if (alreadyRunning) {
        if (ForwardToExistingInstance(files)) return 0;
        // Stale instance file / dead process: fall through and start.
    }
    (void)mutex;

    ApplyFileAssocChoiceOnStartup();

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);

    WNDCLASSW wc{};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = MainProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"EasyPlayerMain";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);

    WNDCLASSW pc{};
    pc.lpfnWndProc = PlaylistProc;
    pc.hInstance = inst;
    pc.lpszClassName = L"EasyPlayerPlaylist";
    pc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    pc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    pc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassW(&pc);

    WNDCLASSW sc{};
    sc.lpfnWndProc = SettingsProc;
    sc.hInstance = inst;
    sc.lpszClassName = L"EasyPlayerSettings";
    sc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    sc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    sc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassW(&sc);

    HWND hwnd = CreateWindowExW(0, L"EasyPlayerMain", L"EasyPlayer",
                                WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                1100, 720, nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;
    ShowWindow(hwnd, showCmd);
    UpdateWindow(hwnd);

    std::wstring err;
    if (!g_mpv.LoadDll(err) || !g_mpv.Init(g_video, false, err)) {
        MessageBoxW(hwnd, err.c_str(), L"EasyPlayer", MB_OK | MB_ICONERROR);
        return 1;
    }
    SubclassVideoChildren();
    if (!StartServer()) {
        MessageBoxW(hwnd, L"로컬 서버 시작 실패", L"EasyPlayer", MB_OK | MB_ICONERROR);
        return 1;
    }
    WriteInstanceFile();
    std::wstring chromeErr;
    if (!LaunchChrome(chromeErr)) {
        MessageBoxW(hwnd,
                    (chromeErr + L"\n영상은 재생되지만 실시간 자막은 받을 수 없습니다.").c_str(),
                    L"EasyPlayer", MB_OK | MB_ICONWARNING);
    } else {
        ApplyChromeWindowModeSoon();  // always ghost-hidden
        SyncCaptionPrefOnStartup();
    }
    ApplyVolume();
    if (!files.empty()) LoadFiles(files);
    StartUpdateLoop();
    SetFocus(hwnd);
    RefreshUi();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}
