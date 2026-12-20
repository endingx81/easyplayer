// EasyPlayer v1.1.17
// v1.1.17: loudness-normalize transcoded audio (loudnorm -16 LUFS).
// A quiet source (measured: an MPEG-PS .mpg at -37 LUFS integrated,
// mean -40 dB) plays audibly only at high volume and Chrome Live
// Caption cannot hear the speech, so no captions appear. Copy modes
// (direct/remux) keep the original audio untouched.
// v1.1.16: fullscreen control bar auto-hides (page-side overlay;
// mouse move shows it, idle hides it and the cursor).
// v1.1.15: fullscreen no longer shows Chrome's "press Esc to exit"
// bubble. The Fullscreen API (and F11/browser fullscreen too) always
// shows that exit instruction; there is no flag/policy to hide it.
// Instead the launcher resizes the Chrome --app window so the page
// viewport exactly fills the monitor with the title bar pushed
// off-screen (borderless). Chrome is not in a fullscreen state, so
// no bubble appears. SWP_NOSENDCHANGING is required: Chrome clamps
// the window height to screen+20px in WM_WINDOWPOSCHANGING, which
// left a strip uncovered (measured 2026-12-20 on the user's PC:
// viewport exactly 1024x768 on a 1024x768 screen, fs=false, exact
// restore). Enter/F/button/double-click/Esc/F11 all toggle this.
// v1.1.14: Enter toggles fullscreen on the player surface (native
// Enter still wins in settings/menus and on focused buttons/selects;
// key repeat does not strobe). F/button/double-click/Esc unchanged.
// v1.1.13: playlist window is narrow (280px), opens docked to the
// right of the player window, and has a magnet: it follows the
// player when docked and snaps to either side when dragged near.
// Caption-settings open is fast again (the DevTools HTTP endpoint
// is keep-alive, so reading until close burned the full 3s receive
// timeout per request; now the body is parsed by Content-Length)
// and the button shows a loading spinner while it opens.
// v1.1.12: volume slider widened 50% (56px -> 84px) in player_html.h.
// v1.1.11: update check (launcher side, reusing the shared
// AiOpenUpdater manifest/download/hash helpers). Checks
// ai-open.kr/programs versions.json at startup and every 30 min;
// a newer version only lights an update button on the main bar
// (no popup during playback). The user starts the update from
// the settings window; the launcher downloads Setup.exe, verifies
// its SHA-256 against versions.json, runs the installer with
// --update --wait-pid, closes the player windows, and exits.
// Network failure is silent. UI in player_html.h.
// v1.1.10: caption-settings button actually opens the accessibility
// page. Chrome drops chrome:// URLs passed on the command line
// (opens a new tab instead), so the dedicated profile now launches
// with --remote-debugging-port=0 and the launcher asks that Chrome
// instance over its local DevTools endpoint to open the fixed
// settings page. UI in player_html.h.
// v1.1.9: no volume OSD, playlist in its own window (state synced
// through this server), dragging the video moves the Chrome window
// (page sends deltas, launcher SetWindowPos'es it), same-name
// sidecar subtitles auto-load when subtitles are on, no ambiguous
// standalone "기본" audio label. UI in player_html.h.
// v1.1.8: new app icon (dark rounded square + play triangle +
// subtitle bars) in exe resources, installer, and page favicon;
// registered on ai-open.kr/programs.
// Native launcher: local HTTP server + real Google Chrome in --app mode
// with a dedicated profile, so Chrome Live Caption + Live Translate
// shows auto-translated captions inside the player window.
//
// v1.1.0: bundled ffmpeg/ffprobe. Files Chrome cannot play directly are
// remuxed or transcoded on the fly to fragmented MP4, so (almost) any
// video file plays: AC3/DTS audio, HEVC, AVI/WMV/TS/FLV, ProRes, ...
// Runtime conversion is this C++ launcher spawning the bundled native
// ffmpeg.exe/ffprobe.exe. Python is never used at runtime; it exists
// only in tools/verify.py (development test script, not shipped).
// v1.1.7: standard player layout (play/pause button, volume at the
// right end), all subtitle controls behind one CC button menu,
// first text subtitle track auto-selected, subtitles cleared on
// file switch. UI in player_html.h.
// v1.1.6: CC subtitle toggle, right-click program menu, compact
// icon-only main bar, silent background copy (no copy UI). UI in
// player_html.h.
// v1.1.5: frequent playback controls back on the main bar, settings
// window holds true settings only (Windows dialog look), wheel
// volume works anywhere in the window. UI in player_html.h.
// v1.1.4: player UI overhaul (minimal main bar, settings menu,
// spacebar-only pause, arrow-key skip, wheel volume) in player_html.h.
// v1.1.3: dropped files play immediately exactly like files opened via
// the dialog/Explorer. The copy of a dropped conversion-needed file
// runs in the background while ffmpeg already converts from the
// growing temp file; opening method must never change behavior.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wincrypt.h>
#include <shlobj.h>
#include <shellapi.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <thread>
#include <atomic>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include "player_html.h"
#include "../../common/AiOpenUpdater.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "dwmapi.lib")

// ---------- media items ----------
struct TrackInfo {
    int index = -1;
    std::string codec;
    std::string lang;
    std::string title;
    int channels = 0;
    bool isDefault = false;
    bool attachedPic = false;
    bool textSub = false;  // subtitles only
};
struct MediaItem {
    std::wstring path;
    std::wstring displayName;  // dropped file name (temp path has a prefix)
    bool tempFile = false;
    // Dropped-file background copy state (v1.1.3). Playback starts
    // before the copy finishes; these fields track the copy frontier.
    bool uploading = false;
    bool uploadDone = false;
    bool uploadFailed = false;
    bool uploadCancelled = false;
    bool released = false;  // replaced: temp copy deleted / being deleted
    long long uploadTotal = 0;
    long long uploadReceived = 0;
    bool probed = false;
    bool probeOk = false;
    double duration = 0;
    std::string formatName;
    int videoIndex = -1;
    std::string videoCodec;
    std::string videoPixFmt;
    int width = 0, height = 0;
    std::vector<TrackInfo> audios;
    std::vector<TrackInfo> subs;
    int defaultAudio = -1;  // stream index
};
static std::vector<MediaItem> g_items;
static std::mutex g_itemsMutex;

static std::string g_token;
static std::atomic<long long> g_lastBeat{0};
static std::atomic<long long> g_byeAt{0};
static bool g_selfTest = false;
static bool g_instanceTest = false;  // single-instance test: server only, no Chrome
static int g_port = 0;
static std::wstring g_selfTestInfoPath;
static std::wstring g_chromePath;
static std::wstring g_profileDir;
static std::wstring g_ffmpegPath;
static std::wstring g_ffprobePath;
static std::atomic<long long> g_lastSettingsOpen{0};
static std::atomic<int> g_encoder{-1};  // -1 unknown, 0 x264, 1 nvenc, 2 qsv, 3 amf
static std::mutex g_streamMutex;
static const wchar_t* kAppVersion = L"1.1.17";
static bool g_magnetTest = false;  // --magnet-test: run magnet loop in selftest
// Update test hooks (honored only in --selftest/--instance-test):
// fake manifest URL, simulated current version, and download+verify
// without launching the installer.
static std::wstring g_updateManifestOverride;
static std::wstring g_updateCurrentOverride;
static bool g_updateNoLaunch = false;
static std::atomic<bool> g_updateExit{false};  // installer launched: exit now
static std::map<size_t, HANDLE> g_itemProc;  // item index -> ffmpeg process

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
static std::wstring ExeDir() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring p = exe;
    size_t s = p.find_last_of(L"\\/");
    return (s == std::wstring::npos) ? L"." : p.substr(0, s);
}
static std::wstring MimeOf(const std::wstring& path) {
    std::wstring e = ExtOf(path);
    if (e == L".mp4" || e == L".m4v") return L"video/mp4";
    if (e == L".mkv" || e == L".mka") return L"video/x-matroska";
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
    static const wchar_t* exts[] = {
        L".mp4",L".mkv",L".webm",L".mov",L".m4v",L".avi",L".wmv",L".asf",
        L".ts",L".m2ts",L".mts",L".flv",L".mpg",L".mpeg",L".vob",L".divx",
        L".3gp",L".3g2",L".rm",L".rmvb",L".ogv",L".f4v",L".mxf",
        L".mp3",L".wav",L".ogg",L".oga",L".flac",L".m4a",L".aac",L".opus",
        L".wma",L".ape",L".mka",L".aiff",L".aif",L".ac3",L".dts"};
    std::wstring e = ExtOf(path);
    for (auto x : exts) if (e == x) return true;
    return false;
}

// ---------- process helpers ----------
static std::wstring QuoteArg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring o = L"\"";
    int bs = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { bs++; continue; }
        if (c == L'"') { o.append(bs * 2 + 1, L'\\'); o += L'"'; bs = 0; continue; }
        o.append(bs, L'\\'); bs = 0; o += c;
    }
    o.append(bs * 2, L'\\');
    o += L'"';
    return o;
}
static std::wstring BuildCmd(const std::vector<std::wstring>& args) {
    std::wstring cmd;
    for (size_t i = 0; i < args.size(); i++) {
        if (i) cmd += L' ';
        cmd += QuoteArg(args[i]);
    }
    return cmd;
}
// Run a process, capture stdout. Returns exit code, or -1 on spawn failure.
static int RunCapture(const std::vector<std::wstring>& args, std::string& out,
                      DWORD timeoutMs = 30000) {
    out.clear();
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = nul;
    si.hStdInput = nul;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = BuildCmd(args);
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(rd); return -1; }
    CloseHandle(pi.hThread);
    // Read stdout on a side thread so a full pipe cannot deadlock the wait.
    std::thread reader([rd, &out]() {
        char buf[16384];
        DWORD got = 0;
        while (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got > 0)
            out.append(buf, got);
    });
    DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    if (wait == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 5000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    reader.join();
    CloseHandle(rd);
    return (int)code;
}
static std::wstring FindTool(const wchar_t* name) {
    std::wstring dir = ExeDir();
    std::vector<std::wstring> cand = {
        dir + L"\\" + name,
        dir + L"\\ffmpeg\\" + name,
        dir + L"\\..\\..\\ffmpeg\\" + name,  // dev: bin\Release -> project\ffmpeg
    };
    for (auto& c : cand) if (FileExistsW(c)) return c;
    wchar_t found[MAX_PATH] = {};
    if (SearchPathW(nullptr, name, nullptr, MAX_PATH, found, nullptr) > 0)
        return found;
    return L"";
}

// ---------- minimal JSON parser (for ffprobe output) ----------
struct Json {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;
    const Json* Get(const char* key) const {
        if (type != Obj) return nullptr;
        for (auto& kv : obj) if (kv.first == key) return &kv.second;
        return nullptr;
    }
    std::string S(const char* key, const std::string& def = "") const {
        const Json* j = Get(key);
        if (!j) return def;
        if (j->type == Str) return j->str;
        if (j->type == Num) { char b[64]; snprintf(b, sizeof(b), "%g", j->num); return b; }
        return def;
    }
    double N(const char* key, double def = 0) const {
        const Json* j = Get(key);
        if (!j) return def;
        if (j->type == Num) return j->num;
        if (j->type == Str) return atof(j->str.c_str());
        return def;
    }
};
struct JsonParser {
    const char* p;
    explicit JsonParser(const std::string& s) : p(s.c_str()) {}
    void Ws() { while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++; }
    bool Parse(Json& out) { Ws(); return Value(out); }
    bool Value(Json& out) {
        Ws();
        if (*p == '{') {
            out.type = Json::Obj; p++; Ws();
            if (*p == '}') { p++; return true; }
            for (;;) {
                Json k; if (!Value(k) || k.type != Json::Str) return false;
                Ws(); if (*p != ':') return false; p++;
                Json v; if (!Value(v)) return false;
                out.obj.emplace_back(k.str, std::move(v));
                Ws();
                if (*p == ',') { p++; continue; }
                if (*p == '}') { p++; return true; }
                return false;
            }
        }
        if (*p == '[') {
            out.type = Json::Arr; p++; Ws();
            if (*p == ']') { p++; return true; }
            for (;;) {
                Json v; if (!Value(v)) return false;
                out.arr.push_back(std::move(v));
                Ws();
                if (*p == ',') { p++; continue; }
                if (*p == ']') { p++; return true; }
                return false;
            }
        }
        if (*p == '"') return String(out);
        if (strncmp(p, "true", 4) == 0) { out.type = Json::Bool; out.b = true; p += 4; return true; }
        if (strncmp(p, "false", 5) == 0) { out.type = Json::Bool; out.b = false; p += 5; return true; }
        if (strncmp(p, "null", 4) == 0) { out.type = Json::Null; p += 4; return true; }
        char* end = nullptr;
        double d = strtod(p, &end);
        if (end == p) return false;
        out.type = Json::Num; out.num = d; p = end; return true;
    }
    bool String(Json& out) {
        out.type = Json::Str; p++;  // opening quote
        std::string s;
        while (*p && *p != '"') {
            if (*p == '\\') {
                p++;
                switch (*p) {
                    case 'n': s += '\n'; break;
                    case 't': s += '\t'; break;
                    case 'r': s += '\r'; break;
                    case 'b': s += '\b'; break;
                    case 'f': s += '\f'; break;
                    case 'u': {
                        unsigned cp = 0;
                        for (int i = 0; i < 4 && isxdigit((unsigned char)p[1]); i++) {
                            p++;
                            cp = cp * 16 + (isdigit((unsigned char)*p)
                                                ? *p - '0'
                                                : (tolower((unsigned char)*p) - 'a' + 10));
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF && p[1] == '\\' && p[2] == 'u') {
                            unsigned lo = 0;
                            const char* q = p + 2;
                            for (int i = 0; i < 4 && isxdigit((unsigned char)q[1]); i++) {
                                q++;
                                lo = lo * 16 + (isdigit((unsigned char)*q)
                                                    ? *q - '0'
                                                    : (tolower((unsigned char)*q) - 'a' + 10));
                            }
                            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                                p = q;
                            }
                        }
                        wchar_t wbuf[2] = {(wchar_t)cp, 0};
                        if (cp > 0xFFFF) {
                            unsigned v = cp - 0x10000;
                            wbuf[0] = (wchar_t)(0xD800 + (v >> 10));
                            wbuf[1] = (wchar_t)(0xDC00 + (v & 0x3FF));
                            s += WideToUtf8(std::wstring(wbuf, 2));
                        } else {
                            s += WideToUtf8(std::wstring(wbuf, 1));
                        }
                        break;
                    }
                    default: s += *p; break;
                }
                p++;
            } else {
                s += *p++;
            }
        }
        if (*p == '"') p++;
        out.str = s;
        return true;
    }
};

// ---------- probing & mode decision ----------
static bool IsTextSubCodec(const std::string& c) {
    static const char* ok[] = {"subrip","ass","ssa","mov_text","webvtt","text",
                               "microdvd","mpl2","pjs","vplayer","ttml","srt"};
    for (auto x : ok) if (c == x) return true;
    return false;
}
static void ResetProbe(MediaItem& it) {
    it.probed = false;
    it.probeOk = false;
    it.duration = 0;
    it.formatName.clear();
    it.videoIndex = -1;
    it.videoCodec.clear();
    it.videoPixFmt.clear();
    it.width = 0; it.height = 0;
    it.audios.clear();
    it.subs.clear();
    it.defaultAudio = -1;
}
static void ProbeItem(MediaItem& it) {
    if (it.probed) return;
    it.probed = true;
    if (g_ffprobePath.empty()) {
        if (it.uploading) it.probed = false;
        return;
    }
    std::string out;
    std::vector<std::wstring> args = {
        g_ffprobePath, L"-v", L"error",
        L"-show_entries",
        L"format=duration,format_name:stream=index,codec_type,codec_name,width,height,channels,pix_fmt,duration:stream_tags=language,title:stream_disposition=default,attached_pic",
        L"-of", L"json", L"--", it.path};
    int code = RunCapture(args, out, 20000);
    if (code != 0 || out.empty()) {
        // Still being copied: the header may not have arrived yet.
        // Never cache this failure, or playback would wait for the
        // whole copy (the exact bug v1.1.3 exists to remove).
        if (it.uploading) it.probed = false;
        return;
    }
    Json root;
    if (!JsonParser(out).Parse(root)) {
        if (it.uploading) it.probed = false;
        return;
    }
    const Json* fmt = root.Get("format");
    if (fmt) {
        it.duration = fmt->N("duration", 0);
        it.formatName = fmt->S("format_name");
    }
    const Json* streams = root.Get("streams");
    if (streams && streams->type == Json::Arr) {
        for (const Json& st : streams->arr) {
            std::string type = st.S("codec_type");
            TrackInfo ti;
            ti.index = (int)st.N("index", -1);
            ti.codec = st.S("codec_name");
            ti.channels = (int)st.N("channels", 0);
            const Json* tags = st.Get("tags");
            if (tags) { ti.lang = tags->S("language"); ti.title = tags->S("title"); }
            const Json* disp = st.Get("disposition");
            if (disp) {
                ti.isDefault = disp->N("default", 0) != 0;
                ti.attachedPic = disp->N("attached_pic", 0) != 0;
            }
            if (it.duration <= 0) it.duration = st.N("duration", 0);
            if (type == "video" && !ti.attachedPic && it.videoIndex < 0) {
                it.videoIndex = ti.index;
                it.videoCodec = ti.codec;
                it.videoPixFmt = st.S("pix_fmt");
                it.width = (int)st.N("width", 0);
                it.height = (int)st.N("height", 0);
            } else if (type == "audio") {
                it.audios.push_back(ti);
            } else if (type == "subtitle") {
                ti.textSub = IsTextSubCodec(ti.codec);
                it.subs.push_back(ti);
            }
        }
    }
    if (!it.audios.empty()) {
        it.defaultAudio = it.audios[0].index;
        for (auto& a : it.audios) if (a.isDefault) { it.defaultAudio = a.index; break; }
    }
    it.probeOk = (it.videoIndex >= 0 || !it.audios.empty());
    if (it.uploading) {
        if (!it.probeOk) {
            // Header not copied yet (or moov at the end): allow a retry
            // as more of the file arrives instead of caching failure.
            it.probed = false;
        } else if (it.duration > 0 && it.uploadReceived > 0 &&
                   it.uploadTotal > it.uploadReceived &&
                   it.formatName.find("mpegts") != std::string::npos) {
            // ffprobe estimates TS duration from the bytes present so
            // far; scale it to the full size. Re-probed exactly when
            // the copy completes.
            it.duration *= (double)it.uploadTotal / (double)it.uploadReceived;
        }
    }
}
static bool VideoOk(const MediaItem& it) {
    if (it.videoIndex < 0) return true;  // audio-only
    const std::string& c = it.videoCodec;
    if (c == "vp8" || c == "vp9" || c == "av1") return true;
    if (c == "h264") {
        // Hi10P / 12-bit H.264 does not decode in Chrome.
        if (it.videoPixFmt.find("10") != std::string::npos ||
            it.videoPixFmt.find("12") != std::string::npos) return false;
        return true;
    }
    return false;  // hevc included: hardware decode is not guaranteed
}
static bool ContainerDirect(const MediaItem& it) {
    // format_name is comma-separated, e.g. "mov,mp4,m4a,3gp,3g2,mj2"
    std::string f = "," + it.formatName + ",";
    static const char* ok[] = {",mp4,", ",mov,", ",matroska,", ",webm,",
                               ",mp3,", ",wav,", ",ogg,", ",flac,", ",aac,"};
    for (auto x : ok) if (f.find(x) != std::string::npos) return true;
    return false;
}
// mode: direct / remux / audioconv / fullconv / none
static std::string ModeFor(const MediaItem& it, int audioIdx) {
    if (!it.probeOk) return g_ffmpegPath.empty() ? "direct" : "fullconv";
    const TrackInfo* audio = nullptr;
    for (auto& a : it.audios) if (a.index == audioIdx) audio = &a;
    if (!audio && !it.audios.empty()) audio = &it.audios[0];
    bool vOk = VideoOk(it);
    std::string ac = audio ? audio->codec : "";
    bool aDirect = (!audio || ac == "aac" || ac == "mp3" || ac == "opus" ||
                    ac == "vorbis" || (it.videoIndex < 0 && ac == "flac"));
    bool aRemux = (!audio || ac == "aac" || ac == "mp3");  // copyable into MP4
    bool defaultAudio = (!audio || audio->index == it.defaultAudio);
    if (vOk && aDirect && ContainerDirect(it) && defaultAudio) return "direct";
    if (vOk && aRemux) return "remux";
    if (vOk) return "audioconv";
    return "fullconv";
}

// ---------- hardware encoder detection ----------
static void DetectEncoder() {
    if (g_ffmpegPath.empty()) { g_encoder = 0; return; }
    struct Cand { int id; const wchar_t* name; };
    static const Cand cands[] = {{1, L"h264_nvenc"}, {2, L"h264_qsv"}, {3, L"h264_amf"}};
    for (auto& c : cands) {
        std::string out;
        std::vector<std::wstring> args = {
            g_ffmpegPath, L"-hide_banner", L"-loglevel", L"error", L"-nostdin",
            L"-f", L"lavfi", L"-i", L"color=black:s=320x240:r=30:d=0.1",
            L"-frames:v", L"3", L"-c:v", c.name, L"-f", L"null", L"-"};
        if (RunCapture(args, out, 20000) == 0) { g_encoder = c.id; return; }
    }
    g_encoder = 0;  // libx264
}
static int Encoder() {
    int e = g_encoder.load();
    if (e < 0) { DetectEncoder(); e = g_encoder.load(); }
    return e;
}

// ---------- Chrome discovery / profile ----------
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
static std::wstring AppDataDir() {
    wchar_t local[MAX_PATH] = {};
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    return std::wstring(local) + L"\\EasyPlayer";
}
static std::wstring ProfileDir() {
    return AppDataDir() + L"\\ChromeProfile";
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

// Launch the player window: real Chrome in --app mode with the dedicated
// profile. Autoplay is allowed because this profile exists only for
// EasyPlayer; a file opened from Explorer must start playing with sound
// without an extra click (Chrome otherwise blocks play() with audio).
static bool LaunchChromeWindow(int playServerIndex = -1) {
    if (g_chromePath.empty()) g_chromePath = FindChrome();
    if (g_chromePath.empty() || g_port == 0) return false;
    if (g_profileDir.empty()) g_profileDir = ProfileDir();
    SeedProfileIfNew(g_profileDir);
    std::wstring url = L"http://127.0.0.1:" + std::to_wstring(g_port) + L"/" +
                       Utf8ToWide(g_token) + L"/";
    if (playServerIndex >= 0) url += L"#play=" + std::to_wstring(playServerIndex);
    std::wstring cmd = L"\"" + g_chromePath + L"\" --app=" + url +
        L" --user-data-dir=\"" + g_profileDir + L"\"" +
        L" --no-first-run --no-default-browser-check --window-size=1280,800"
        L" --autoplay-policy=no-user-gesture-required"
        // Lets OpenCaptionSettings ask this instance to open the
        // accessibility settings page (command-line chrome:// URLs
        // are dropped by Chrome). Port is picked by Chrome and read
        // back from DevToolsActivePort in the profile dir.
        L" --remote-debugging-port=0";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                        0, nullptr, nullptr, &si, &pi)) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
struct FindWinCtx { const wchar_t* part; const wchar_t* exclude; HWND found; };
static BOOL CALLBACK FindWindowProc(HWND hwnd, LPARAM lp) {
    if (!(GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_VISIBLE)) return TRUE;
    wchar_t title[512] = {};
    InternalGetWindowText(hwnd, title, 512);
    FindWinCtx* ctx = (FindWinCtx*)lp;
    if (wcsstr(title, ctx->part) != nullptr &&
        (!ctx->exclude || wcsstr(title, ctx->exclude) == nullptr)) {
        ctx->found = hwnd;
        return FALSE;
    }
    return TRUE;
}
static HWND FindWindowByTitle(const wchar_t* part, const wchar_t* exclude) {
    FindWinCtx ctx{part, exclude, nullptr};
    EnumWindows(FindWindowProc, (LPARAM)&ctx);
    return ctx.found;
}
// The main player window (not the separate playlist window).
static HWND FindPlayerWindow() {
    return FindWindowByTitle(L"EasyPlayer", L"재생목록");
}
static void BringWindowToFront(HWND hwnd) {
    if (!hwnd) return;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_ASYNCWINDOWPOS);
    SetForegroundWindow(hwnd);
}
static void BringPlayerWindowToFront() {
    BringWindowToFront(FindPlayerWindow());
}
// ---------- playlist magnet (dock + snap, v1.1.13) ----------
// The playlist window is narrow, opens attached to the right side
// of the player window, follows it while docked, and snaps to
// either side when dragged near (user request: "목록창은 오른쪽에
// 붙고 자석기능이 있고, 좌우가 좁아야지"). Chrome --app windows
// cannot be parented, so the launcher watches both HWNDs in a
// thread and SetWindowPos'es the playlist window. Positions use
// DWM extended frame bounds (the visible edges), not the raw
// window rect, so "attached" means no visible gap/overlap.
static const int kPlaylistWidth = 280;
static const int kSnapThreshold = 28;
enum class DockSide { None, Right, Left };
struct MagnetState {
    std::mutex m;
    HWND main = nullptr, pl = nullptr;
    DockSide dock = DockSide::None;
    int dockDy = 0;          // playlist top - player top while docked
    bool syncHeight = false; // playlist height matched player's at dock
    RECT lastMain{}, lastPl{}, expectedPl{}, plCandidate{};
    bool hasLast = false, hasExpected = false, plUserMoving = false;
    long long expectedAt = 0;  // async move may land a bit late
    long long plStableSince = 0;
    bool threadStarted = false;
};
static MagnetState g_magnet;
static int RectW(const RECT& r) { return (int)(r.right - r.left); }
static int RectH(const RECT& r) { return (int)(r.bottom - r.top); }
static bool RectNear(const RECT& a, const RECT& b, int tol) {
    return abs((int)a.left - (int)b.left) <= tol &&
           abs((int)a.top - (int)b.top) <= tol &&
           abs((int)a.right - (int)b.right) <= tol &&
           abs((int)a.bottom - (int)b.bottom) <= tol;
}
static bool PosNear(const RECT& a, const RECT& b, int tol) {
    return abs((int)a.left - (int)b.left) <= tol &&
           abs((int)a.top - (int)b.top) <= tol;
}
static bool VisualRect(HWND hwnd, RECT& out) {
    if (!hwnd || !GetWindowRect(hwnd, &out)) return false;
    RECT frame{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                        &frame, sizeof(frame))) &&
        RectW(frame) > 0 && RectH(frame) > 0)
        out = frame;
    return true;
}
// Move/resize so the *visible* frame lands at x,y,w,h.
static bool MoveWindowVisual(HWND hwnd, int x, int y, int w, int h) {
    RECT rc{}, frame{};
    if (!GetWindowRect(hwnd, &rc)) return false;
    frame = rc;
    DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame,
                          sizeof(frame));
    int winX = x - (int)(frame.left - rc.left);
    int winY = y - (int)(frame.top - rc.top);
    int winW = w - (RectW(frame) - RectW(rc));
    int winH = h - (RectH(frame) - RectH(rc));
    return SetWindowPos(hwnd, nullptr, winX, winY, winW, winH,
                        SWP_NOZORDER | SWP_NOACTIVATE |
                            SWP_ASYNCWINDOWPOS) != FALSE;
}
static void WorkAreaFor(HWND hwnd, RECT& work, RECT& monitor) {
    work = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN),
                GetSystemMetrics(SM_CYSCREEN)};
    monitor = work;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{}; mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        work = mi.rcWork;
        monitor = mi.rcMonitor;
    }
}
static bool TitleMatches(HWND hwnd, const wchar_t* part,
                         const wchar_t* exclude) {
    if (!hwnd || !IsWindow(hwnd) ||
        !(GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_VISIBLE))
        return false;
    wchar_t title[512] = {};
    InternalGetWindowText(hwnd, title, 512);
    return wcsstr(title, part) != nullptr &&
           (!exclude || wcsstr(title, exclude) == nullptr);
}
// Caller holds g_magnet.m.
static void RefreshMagnetWindowsLocked() {
    if (!TitleMatches(g_magnet.main, L"EasyPlayer", L"재생목록")) {
        HWND found = FindPlayerWindow();
        if (found != g_magnet.main) {
            g_magnet.main = found;
            g_magnet.hasLast = false;
        }
    }
    if (!TitleMatches(g_magnet.pl, L"재생목록", nullptr)) {
        HWND found = FindWindowByTitle(L"재생목록", nullptr);
        if (found != g_magnet.pl) {
            g_magnet.pl = found;
            g_magnet.dock = DockSide::None;
            g_magnet.hasLast = false;
            g_magnet.hasExpected = false;
            g_magnet.plUserMoving = false;
        }
    }
}
// Caller holds g_magnet.m. Reposition the docked playlist window
// against the player's current rect.
static void ApplyDockLocked(const RECT& mainRc) {
    if (g_magnet.dock == DockSide::None || !g_magnet.pl) return;
    RECT plRc{}, work{}, monitor{};
    if (!VisualRect(g_magnet.pl, plRc)) return;
    WorkAreaFor(g_magnet.main, work, monitor);
    int w = RectW(plRc);
    int h = g_magnet.syncHeight ? RectH(mainRc) : RectH(plRc);
    h = std::max(240, std::min(h, RectH(work)));
    int x = (g_magnet.dock == DockSide::Right)
                ? (int)mainRc.right
                : (int)mainRc.left - w;
    int y = (int)mainRc.top + g_magnet.dockDy;
    y = std::max((int)work.top, std::min(y, (int)work.bottom - h));
    MoveWindowVisual(g_magnet.pl, x, y, w, h);
    g_magnet.expectedPl = RECT{x, y, x + w, y + h};
    g_magnet.hasExpected = true;
    g_magnet.expectedAt = (long long)GetTickCount64();
    g_magnet.lastPl = g_magnet.expectedPl;
}
// Caller holds g_magnet.m. Attach the playlist window to a side of
// the player (right by default), narrow, top-aligned, clamped to
// the work area. Falls back to the other side, then to an overlay
// at the right edge of the work area (undocked) if neither fits.
static bool DockPlaylistLocked(DockSide side, bool resize) {
    RefreshMagnetWindowsLocked();
    if (!g_magnet.main || !g_magnet.pl) return false;
    RECT mainRc{}, plRc{}, work{}, monitor{};
    if (!VisualRect(g_magnet.main, mainRc) ||
        !VisualRect(g_magnet.pl, plRc))
        return false;
    WorkAreaFor(g_magnet.main, work, monitor);
    int w = resize ? kPlaylistWidth : RectW(plRc);
    int h = resize ? std::max(360, std::min(RectH(mainRc), RectH(work)))
                   : RectH(plRc);
    int xRight = (int)mainRc.right;
    int xLeft = (int)mainRc.left - w;
    DockSide dock = side;
    int x = (side == DockSide::Right) ? xRight : xLeft;
    if (x < work.left || x + w > work.right) {
        int otherX = (side == DockSide::Right) ? xLeft : xRight;
        if (otherX >= work.left && otherX + w <= work.right) {
            x = otherX;
            dock = (side == DockSide::Right) ? DockSide::Left
                                             : DockSide::Right;
        } else {
            x = (int)work.right - w;
            dock = DockSide::None;
        }
    }
    int y = std::max((int)work.top,
                     std::min((int)mainRc.top, (int)work.bottom - h));
    MoveWindowVisual(g_magnet.pl, x, y, w, h);
    g_magnet.dock = dock;
    g_magnet.dockDy = y - (int)mainRc.top;
    g_magnet.syncHeight = (h == RectH(mainRc));
    g_magnet.expectedPl = RECT{x, y, x + w, y + h};
    g_magnet.hasExpected = true;
    g_magnet.expectedAt = (long long)GetTickCount64();
    g_magnet.lastPl = g_magnet.expectedPl;
    g_magnet.lastMain = mainRc;
    g_magnet.hasLast = true;
    g_magnet.plUserMoving = false;
    return true;
}
static void MagnetLoop() {
    for (;;) {
        Sleep(30);
        std::lock_guard<std::mutex> lk(g_magnet.m);
        RefreshMagnetWindowsLocked();
        if (!g_magnet.main || !g_magnet.pl) {
            g_magnet.dock = DockSide::None;
            g_magnet.hasLast = false;
            continue;
        }
        RECT mainRc{}, plRc{}, work{}, monitor{};
        if (!VisualRect(g_magnet.main, mainRc) ||
            !VisualRect(g_magnet.pl, plRc))
            continue;
        WorkAreaFor(g_magnet.main, work, monitor);
        // Maximized / minimized / fullscreen player: never drag the
        // playlist off-screen after it. Undock and clamp it inside
        // the work area once; the user can re-snap afterwards.
        bool covered = IsZoomed(g_magnet.main) ||
                       IsIconic(g_magnet.main) ||
                       (RectW(mainRc) >= RectW(monitor) - 2 &&
                        RectH(mainRc) >= RectH(monitor) - 2);
        if (covered) {
            if (g_magnet.dock != DockSide::None) {
                g_magnet.dock = DockSide::None;
                int w = RectW(plRc), h = RectH(plRc);
                int x = std::max((int)work.left,
                                 std::min((int)plRc.left,
                                          (int)work.right - w));
                int y = std::max((int)work.top,
                                 std::min((int)plRc.top,
                                          (int)work.bottom - h));
                if (x != plRc.left || y != plRc.top) {
                    MoveWindowVisual(g_magnet.pl, x, y, w, h);
                    g_magnet.expectedPl = RECT{x, y, x + w, y + h};
                    g_magnet.hasExpected = true;
    g_magnet.expectedAt = (long long)GetTickCount64();
                    plRc = g_magnet.expectedPl;
                }
            }
            g_magnet.lastMain = mainRc;
            g_magnet.lastPl = plRc;
            g_magnet.hasLast = true;
            continue;
        }
        if (!g_magnet.hasLast) {
            g_magnet.lastMain = mainRc;
            g_magnet.lastPl = plRc;
            g_magnet.hasLast = true;
            g_magnet.plUserMoving = true;
            g_magnet.plCandidate = plRc;
            g_magnet.plStableSince = (long long)GetTickCount64();
            continue;
        }
        long long now = (long long)GetTickCount64();
        bool plChanged = !RectNear(plRc, g_magnet.lastPl, 2);
        bool plOurs = g_magnet.hasExpected &&
                      PosNear(plRc, g_magnet.expectedPl, 4);
        bool plAwaiting = g_magnet.hasExpected && !plOurs &&
                          now - g_magnet.expectedAt < 600;
        if (plAwaiting) {
            // Async SetWindowPos has not landed yet; the old rect
            // is not a user move.
        } else if (plOurs) {
            g_magnet.hasExpected = false;
            g_magnet.plUserMoving = false;
            g_magnet.lastPl = plRc;
        } else if (plChanged) {
            g_magnet.hasExpected = false;
            // The user (or Chrome) moved/resized the playlist.
            // Docking breaks until it settles near a side again.
            g_magnet.dock = DockSide::None;
            g_magnet.plUserMoving = true;
            g_magnet.plCandidate = plRc;
            g_magnet.plStableSince = now;
            g_magnet.lastPl = plRc;
        }
        // Snap once the playlist window settles near a side.
        if (g_magnet.plUserMoving &&
            RectNear(plRc, g_magnet.plCandidate, 2) &&
            now - g_magnet.plStableSince >= 120) {
            g_magnet.plUserMoving = false;
            int overlap = std::min((int)plRc.bottom, (int)mainRc.bottom) -
                          std::max((int)plRc.top, (int)mainRc.top);
            if (overlap >= 40) {
                int gapRight = abs((int)plRc.left - (int)mainRc.right);
                int gapLeft = abs((int)plRc.right - (int)mainRc.left);
                DockSide side = DockSide::None;
                if (gapRight <= kSnapThreshold &&
                    gapRight <= gapLeft)
                    side = DockSide::Right;
                else if (gapLeft <= kSnapThreshold)
                    side = DockSide::Left;
                if (side != DockSide::None) {
                    int w = RectW(plRc), h = RectH(plRc);
                    int x = (side == DockSide::Right)
                                ? (int)mainRc.right
                                : (int)mainRc.left - w;
                    int y = std::max((int)work.top,
                                     std::min((int)plRc.top,
                                              (int)work.bottom - h));
                    MoveWindowVisual(g_magnet.pl, x, y, w, h);
                    g_magnet.dock = side;
                    g_magnet.dockDy = y - (int)mainRc.top;
                    g_magnet.syncHeight = (h == RectH(mainRc));
                    g_magnet.expectedPl = RECT{x, y, x + w, y + h};
                    g_magnet.hasExpected = true;
    g_magnet.expectedAt = (long long)GetTickCount64();
                    g_magnet.lastPl = g_magnet.expectedPl;
                }
            }
        }
        // Player moved/resized: docked playlist follows.
        if (!RectNear(mainRc, g_magnet.lastMain, 1) &&
            g_magnet.dock != DockSide::None &&
            !g_magnet.plUserMoving)
            ApplyDockLocked(mainRc);
        g_magnet.lastMain = mainRc;
    }
}
static void EnsureMagnetThread() {
    std::lock_guard<std::mutex> lk(g_magnet.m);
    if (g_magnet.threadStarted) return;
    g_magnet.threadStarted = true;
    std::thread(MagnetLoop).detach();
}
static std::string MagnetStateJson() {
    std::lock_guard<std::mutex> lk(g_magnet.m);
    const char* dock = g_magnet.dock == DockSide::Right  ? "right"
                       : g_magnet.dock == DockSide::Left ? "left"
                                                         : "none";
    return std::string("{\"ok\":true,\"dock\":\"") + dock +
           "\",\"playlistWidth\":" + std::to_string(kPlaylistWidth) + "}";
}
// Borderless fullscreen state (v1.1.15), guarded by g_magnet.m.
// The saved placement restores the exact pre-fullscreen window
// (including maximized), and the saved dock side re-attaches the
// playlist window on exit.
struct BorderlessFsState {
    bool active = false;
    HWND hwnd = nullptr;
    WINDOWPLACEMENT saved{};
    DockSide savedDock = DockSide::None;
};
static BorderlessFsState g_fs;
// Dragging the video moves the window like a title bar. The page
// sends pointer deltas; only the launcher can move the Chrome
// --app window (window.moveTo is a no-op there). A docked
// playlist window moves with it in the same step (tight follow;
// the magnet thread covers native title-bar drags).
static bool MovePlayerWindow(int dx, int dy) {
    std::lock_guard<std::mutex> lk(g_magnet.m);
    RefreshMagnetWindowsLocked();
    HWND hwnd = g_magnet.main;
    if (!hwnd || IsZoomed(hwnd) || IsIconic(hwnd)) return false;
    if (g_fs.active) return false;  // borderless fullscreen: no drag
    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return false;
    if (!SetWindowPos(hwnd, nullptr, rc.left + dx, rc.top + dy, 0, 0,
                      SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                          SWP_ASYNCWINDOWPOS))
        return false;
    RECT mainRc{};
    if (VisualRect(hwnd, mainRc)) {
        // Async move may not have landed yet; use the target rect.
        OffsetRect(&mainRc, dx, dy);
        if (g_magnet.dock != DockSide::None && g_magnet.pl)
            ApplyDockLocked(mainRc);
        g_magnet.lastMain = mainRc;
        g_magnet.hasLast = true;
    }
    return true;
}

// Borderless fullscreen toggle (v1.1.15). Chrome shows the
// "press Esc to exit full screen" bubble for both tab fullscreen
// (Fullscreen API) and browser fullscreen (F11) -- the user
// confirmed F11 shows it too, and Chromium only suppresses it in
// kiosk/app mode. So instead the launcher grows the Chrome --app
// window until the page viewport exactly fills the monitor: the
// title bar and resize borders land off-screen. Chrome stays in a
// normal window state, so no exit bubble is ever shown, and the
// Live Caption bubble floats as usual. The page reports its
// inner/outer sizes; the difference is the Chrome frame (title bar
// on top, uniform resize borders on the sides/bottom -- measured:
// outer-inner 16x39 at dpr 1, client inset 8px sides, title 31px).
// SWP_NOSENDCHANGING is essential: without it Chrome clamps the
// height in WM_WINDOWPOSCHANGING (screen+20px) and a strip at the
// bottom stays uncovered. Returns false when no player window is
// found (page then falls back to the Fullscreen API).
static bool ToggleBorderlessFullscreen(double iw, double ih, double ow,
                                       double oh, double dpr,
                                       bool& nowFullscreen) {
    std::lock_guard<std::mutex> lk(g_magnet.m);
    RefreshMagnetWindowsLocked();
    if (g_fs.active) {
        HWND hwnd = (g_fs.hwnd && IsWindow(g_fs.hwnd)) ? g_fs.hwnd
                                                        : g_magnet.main;
        DockSide dock = g_fs.savedDock;
        WINDOWPLACEMENT saved = g_fs.saved;
        g_fs.active = false;
        g_fs.hwnd = nullptr;
        g_fs.savedDock = DockSide::None;
        nowFullscreen = false;
        if (!hwnd) return true;
        SetWindowPlacement(hwnd, &saved);
        BringWindowToFront(hwnd);
        // Re-attach the playlist window if it was docked before.
        RefreshMagnetWindowsLocked();
        if (dock != DockSide::None && g_magnet.pl)
            DockPlaylistLocked(dock, false);
        return true;
    }
    HWND hwnd = g_magnet.main;
    nowFullscreen = false;
    if (!hwnd || IsIconic(hwnd)) return false;
    if (dpr <= 0 || dpr > 4) dpr = 1;
    int side = (int)std::lround((ow - iw) * dpr / 2.0);
    int chromeH = (int)std::lround((oh - ih) * dpr);
    side = std::max(0, std::min(32, side));
    int title = std::max(0, std::min(80, chromeH - side));
    RECT work{}, monitor{};
    WorkAreaFor(hwnd, work, monitor);
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd, &wp)) return false;
    g_fs.saved = wp;
    g_fs.savedDock = g_magnet.dock;
    g_fs.hwnd = hwnd;
    // HWND_TOP (not TOPMOST): covering the whole monitor makes the
    // taskbar drop behind, while the Live Caption bubble and the
    // playlist window can still float above.
    if (!SetWindowPos(hwnd, HWND_TOP, (int)monitor.left - side,
                      (int)monitor.top - title,
                      RectW(monitor) + 2 * side,
                      RectH(monitor) + title + side,
                      SWP_FRAMECHANGED | SWP_NOSENDCHANGING |
                          SWP_SHOWWINDOW))
        return false;
    g_fs.active = true;
    nowFullscreen = true;
    return true;
}
// On shutdown, never leave the Chrome window in the borderless
// geometry: Chrome would remember the oversized/negative bounds
// and restore them on the next launch.
static void RestoreBorderlessForExit() {
    std::lock_guard<std::mutex> lk(g_magnet.m);
    if (!g_fs.active) return;
    HWND hwnd = (g_fs.hwnd && IsWindow(g_fs.hwnd)) ? g_fs.hwnd : nullptr;
    WINDOWPLACEMENT saved = g_fs.saved;
    g_fs.active = false;
    g_fs.hwnd = nullptr;
    g_fs.savedDock = DockSide::None;
    if (hwnd) SetWindowPlacement(hwnd, &saved);
}
// If the player was closed while in borderless fullscreen, Chrome
// remembers the oversized bounds (title bar off-screen) and would
// restore them on the next launch. Pull the window back into the
// work area once at startup when its title bar is off-screen.
static void FixOffscreenTitleBar() {
    for (int i = 0; i < 40; i++) {
        Sleep(250);
        HWND hwnd = FindPlayerWindow();
        if (!hwnd) continue;
        RECT rc{}, work{}, monitor{};
        if (!GetWindowRect(hwnd, &rc)) continue;
        WorkAreaFor(hwnd, work, monitor);
        if (rc.top >= monitor.top) return;  // title bar visible: fine
        int w = std::min(RectW(rc), RectW(work));
        int h = std::min(RectH(rc), RectH(work));
        int x = std::max((int)work.left,
                         std::min((int)rc.left, (int)work.right - w));
        SetWindowPos(hwnd, nullptr, x, (int)work.top, w, h,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        return;
    }
}
// Playlist lives in its own narrow window: a second Chrome --app
// window on the same profile/server, opened attached to the right
// of the player window. Already open -> bring it to front (and
// re-attach it if it was left undocked).
static bool OpenPlaylistWindow() {
    EnsureMagnetThread();
    {
        std::lock_guard<std::mutex> lk(g_magnet.m);
        RefreshMagnetWindowsLocked();
        if (g_magnet.pl) {
            if (g_magnet.dock == DockSide::None)
                DockPlaylistLocked(DockSide::Right, true);
            BringWindowToFront(g_magnet.pl);
            return true;
        }
    }
    if (g_chromePath.empty()) g_chromePath = FindChrome();
    if (g_chromePath.empty() || g_port == 0) return false;
    if (g_profileDir.empty()) g_profileDir = ProfileDir();
    SeedProfileIfNew(g_profileDir);
    std::wstring url = L"http://127.0.0.1:" + std::to_wstring(g_port) + L"/" +
                       Utf8ToWide(g_token) + L"/playlist";
    std::wstring pos;
    {
        std::lock_guard<std::mutex> lk(g_magnet.m);
        RefreshMagnetWindowsLocked();
        RECT mainRc{};
        if (g_magnet.main && VisualRect(g_magnet.main, mainRc))
            pos = L" --window-position=" + std::to_wstring(mainRc.right) +
                  L"," + std::to_wstring(mainRc.top);
    }
    std::wstring cmd = L"\"" + g_chromePath + L"\" --app=" + url +
        L" --user-data-dir=\"" + g_profileDir + L"\"" +
        L" --no-first-run --no-default-browser-check --window-size=280,640" +
        pos + L" --remote-debugging-port=0";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                        0, nullptr, nullptr, &si, &pi)) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    // Chrome may restore its own remembered bounds for the app
    // window, so once the window exists, force it narrow and
    // attached to the player's right side.
    std::thread([]() {
        for (int i = 0; i < 80; i++) {
            Sleep(100);
            std::lock_guard<std::mutex> lk(g_magnet.m);
            RefreshMagnetWindowsLocked();
            if (g_magnet.pl) {
                DockPlaylistLocked(DockSide::Right, true);
                BringWindowToFront(g_magnet.pl);
                return;
            }
        }
    }).detach();
    return true;
}
// Opens the caption-settings page in the SAME dedicated profile.
// The URL is hard-coded on purpose; nothing from the request can
// influence it.
//
// Why not just launch chrome.exe with the URL? Chrome silently
// drops chrome:// URLs passed on the command line and opens a new
// tab instead (verified 2026-12-20 on the user's PC: fresh instance
// and already-running instance, --new-window / plain / --app= all
// landed on chrome://newtab/). So the profile is launched with
// --remote-debugging-port=0 and the launcher asks that running
// Chrome instance, over its loopback DevTools HTTP endpoint, to
// open the one fixed settings page. The port Chrome picked is read
// from DevToolsActivePort in the profile dir.
// True once the full HTTP body arrived. Chrome's DevTools HTTP
// endpoint is keep-alive: it does NOT close the connection even
// when asked (Connection: close), so reading until close burned
// the whole 3s receive timeout on every request -- two requests
// meant ~6s before the caption settings page even started to
// open (measured 2026-12-20). Parse Content-Length / chunked
// framing and return as soon as the body is complete.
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
        return r.size() >= 5 &&
               r.compare(r.size() - 5, 5, "0\r\n\r\n") == 0;
    return false;
}
static bool CdpHttp(int port, const char* method, const std::string& path,
                    std::string& response) {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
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
        size_t sent = 0;
        while (sent < req.size()) {
            int n = send(s, req.data() + sent, (int)(req.size() - sent), 0);
            if (n <= 0) break;
            sent += (size_t)n;
        }
        if (sent == req.size()) {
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
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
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
    // Already open: bring that tab forward instead of piling up tabs.
    std::string list;
    if (CdpHttp(port, "GET", "/json/list", list)) {
        size_t upos = list.find("\"url\": \"chrome://settings/accessibility");
        if (upos != std::string::npos) {
            size_t obj = list.rfind('{', upos);
            size_t ipos = (obj == std::string::npos)
                              ? std::string::npos
                              : list.find("\"id\": \"", obj);
            if (ipos != std::string::npos && ipos < upos) {
                size_t begin = ipos + 7;  // strlen("\"id\": \"")
                size_t end = list.find('"', begin);
                if (end != std::string::npos) {
                    std::string act;
                    if (CdpHttp(port, "GET",
                                "/json/activate/" +
                                    list.substr(begin, end - begin),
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
           created.find("chrome://settings/accessibility") !=
               std::string::npos;
}
static bool OpenCaptionSettings() {
    long long now = (long long)GetTickCount64();
    long long last = g_lastSettingsOpen.load();
    if (last != 0 && now - last < 2000) return true;
    std::wstring profile = g_profileDir.empty() ? ProfileDir() : g_profileDir;
    SeedProfileIfNew(profile);
    for (int attempt = 0; attempt < 3; attempt++) {
        if (OpenCaptionSettingsViaCdp(profile)) {
            g_lastSettingsOpen = now;
            return true;
        }
        Sleep(400);
    }
    // Fallback (e.g. the running instance predates the debugging
    // port): open a normal browser window on the same profile.
    // Chrome drops the chrome:// URL, so this lands on a new tab
    // where the user can still navigate; better than nothing.
    std::wstring chrome = g_chromePath.empty() ? FindChrome() : g_chromePath;
    if (chrome.empty()) return false;
    std::wstring cmd = L"\"" + chrome + L"\" --user-data-dir=\"" + profile +
        L"\" --no-first-run --no-default-browser-check"
        L" --new-window chrome://settings/accessibility";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                        0, nullptr, nullptr, &si, &pi)) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    g_lastSettingsOpen = now;
    return true;
}

// ---------- file association (user opt-in only) ----------
// File association is a system setting change, so it is NEVER registered
// during install or on first launch. easyinstall calls "<exe> --register"
// during install; that is a no-op (see wWinMain). Registration happens
// only when the user turns it on in the player settings, and the choice
// is saved in a consent marker. On startup the saved choice is enforced:
// consented -> (re)register, otherwise remove only EasyPlayer's own
// entries (this also cleans up entries older versions registered
// automatically). The user's default program (UserChoice) is never touched.
static const wchar_t* kAssocExts[] = {
    L".mp4",L".mkv",L".webm",L".mov",L".m4v",L".avi",L".wmv",L".asf",
    L".ts",L".m2ts",L".mts",L".flv",L".mpg",L".mpeg",L".vob",L".divx",
    L".3gp",L".ogv",L".mp3",L".wav",L".ogg",L".flac",L".m4a",L".wma",L".mka"};
static std::wstring AssocConsentPath() {
    return AppDataDir() + L"\\file-assoc-consent.txt";
}
// -1 = never chosen in this version, 0 = user turned it off, 1 = user turned it on
static int ReadAssocConsent() {
    HANDLE h = CreateFileW(AssocConsentPath().c_str(), GENERIC_READ,
                           FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return -1;
    char buf[8] = {}; DWORD got = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);
    return (got > 0 && buf[0] == '1') ? 1 : 0;
}
static void WriteAssocConsent(bool enabled) {
    SHCreateDirectoryExW(nullptr, AppDataDir().c_str(), nullptr);
    HANDLE h = CreateFileW(AssocConsentPath().c_str(), GENERIC_WRITE, 0,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, enabled ? "1" : "0", 1, &written, nullptr);
        CloseHandle(h);
    }
}
static bool IsFileAssocRegistered() {
    HKEY h = nullptr;
    bool ok = RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Classes\\EasyPlayer.Video\\shell\\open\\command",
        0, KEY_READ, &h) == ERROR_SUCCESS;
    if (h) RegCloseKey(h);
    return ok;
}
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
    // Remove only entries EasyPlayer itself created. Other programs'
    // associations and the user's default program are left alone.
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
    if (ReadAssocConsent() == 1) RegisterFileAssoc();
    else UnregisterFileAssoc();  // default off; also cleans legacy entries
}

// ---------- HTTP helpers ----------
static bool SendAll(SOCKET s, const char* data, size_t len) {
    while (len > 0) {
        int chunk = (int)std::min<size_t>(len, 65536);
        int n = send(s, data, chunk, 0);
        if (n <= 0) return false;
        data += n; len -= (size_t)n;
    }
    return true;
}
// Server-sent events to the player page (e.g. a second launch forwards a
// file to the running instance, which tells the page to play it now).
static std::mutex g_eventMutex;
static std::vector<SOCKET> g_eventClients;
// Playlist state published by the main player page, read by the
// separate playlist window. The page owns the list (dropped blob
// items exist only there); the server just relays it.
static std::mutex g_playlistStateMutex;
static std::string g_playlistState = "{\"items\":[]}";
static void BroadcastEvent(const std::string& json) {
    std::string msg = "data: " + json + "\n\n";
    std::lock_guard<std::mutex> lk(g_eventMutex);
    std::vector<SOCKET> alive;
    for (SOCKET c : g_eventClients) {
        if (SendAll(c, msg.data(), msg.size())) alive.push_back(c);
    }
    g_eventClients = alive;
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
// ----- same-name external (sidecar) subtitles -----
// When subtitles are on, a subtitle file next to the video with the
// same file name (movie.srt next to movie.mp4, or movie.ko.srt)
// auto-loads and beats any embedded track.
static std::wstring StemOfW(const std::wstring& name) {
    size_t p = name.find_last_of(L'.');
    return (p == std::wstring::npos) ? name : name.substr(0, p);
}
static std::wstring DirOfW(const std::wstring& path) {
    size_t s = path.find_last_of(L"\\/");
    return (s == std::wstring::npos) ? L"." : path.substr(0, s);
}
static bool IsSidecarExt(const std::wstring& e) {
    return e == L".srt" || e == L".vtt" || e == L".ass" ||
           e == L".ssa" || e == L".smi";
}
// Returns the sidecar subtitle path for a media file, or empty.
// Exact same stem first (srt > vtt > ass > ssa > smi), then a
// language-suffixed variant (movie.ko.srt) found by directory scan.
static std::wstring FindSidecarSubtitle(const std::wstring& mediaPath) {
    std::wstring dir = DirOfW(mediaPath);
    std::wstring stem = StemOfW(BaseName(mediaPath));
    static const wchar_t* exts[] = {L".srt", L".vtt", L".ass", L".ssa", L".smi"};
    for (auto e : exts) {
        std::wstring cand = dir + L"\\" + stem + e;
        if (FileExistsW(cand)) return cand;
    }
    std::wstring lowStem = LowerW(stem);
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return L"";
    std::wstring best;
    int bestRank = 99;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = fd.cFileName;
        if (!IsSidecarExt(ExtOf(name))) continue;
        std::wstring lowStemOfFile = LowerW(StemOfW(name));
        if (lowStemOfFile.size() <= lowStem.size() + 1) continue;
        if (lowStemOfFile.compare(0, lowStem.size(), lowStem) != 0) continue;
        if (lowStemOfFile[lowStem.size()] != L'.') continue;
        int rank = 5;
        for (int i = 0; i < 5; i++)
            if (ExtOf(name) == exts[i]) rank = i;
        if (rank < bestRank) { bestRank = rank; best = dir + L"\\" + name; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best;
}
static bool IsValidUtf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { i++; continue; }
        int need = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC0) ? 1 : -1;
        if (need < 0 || i + need >= s.size()) return false;
        for (int k = 1; k <= need; k++)
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) return false;
        i += need + 1;
    }
    return true;
}
// Subtitle bytes to UTF-8 text. Korean .srt files are often CP949.
static std::string DecodeSubtitleBytes(const std::string& bytes) {
    std::string b = bytes;
    if (b.size() >= 3 && (unsigned char)b[0] == 0xEF &&
        (unsigned char)b[1] == 0xBB && (unsigned char)b[2] == 0xBF)
        b = b.substr(3);
    if (IsValidUtf8(b)) return b;
    int n = MultiByteToWideChar(949, 0, b.c_str(), (int)b.size(), nullptr, 0);
    if (n <= 0) return b;
    std::wstring w(n, L'\0');
    MultiByteToWideChar(949, 0, b.c_str(), (int)b.size(), &w[0], n);
    return WideToUtf8(w);
}
static std::string SrtToVtt(const std::string& text) {
    std::string o = "WEBVTT\n\n";
    size_t i = 0;
    while (i < text.size()) {
        size_t eol = text.find('\n', i);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(i, eol - i);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // 00:00:01,000 --> 00:00:02,000  =>  commas become dots
        if (line.find("-->") != std::string::npos)
            for (auto& c : line) if (c == ',') c = '.';
        o += line + "\n";
        i = eol + 1;
    }
    return o;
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
static std::string ItemJson(size_t idx, MediaItem& it) {
    ProbeItem(it);
    char num[128];
    std::string o = "{";
    o += "\"index\":" + std::to_string(idx);
    o += ",\"name\":\"" + JsonEscape(WideToUtf8(
        it.displayName.empty() ? BaseName(it.path) : it.displayName)) + "\"";
    o += ",\"temp\":" + std::string(it.tempFile ? "true" : "false");
    o += ",\"uploading\":" + std::string(it.uploading ? "true" : "false");
    o += ",\"received\":" + std::to_string(it.uploadReceived);
    o += ",\"total\":" + std::to_string(it.uploadTotal);
    o += ",\"src\":\"media/" + std::to_string(idx) + "\"";
    o += ",\"mode\":\"" + ModeFor(it, it.defaultAudio) + "\"";
    snprintf(num, sizeof(num), "%.3f", it.duration);
    o += ",\"duration\":" + std::string(num);
    o += ",\"width\":" + std::to_string(it.width);
    o += ",\"height\":" + std::to_string(it.height);
    o += ",\"defaultAudio\":" + std::to_string(it.defaultAudio);
    o += ",\"audios\":[";
    for (size_t i = 0; i < it.audios.size(); i++) {
        auto& a = it.audios[i];
        if (i) o += ",";
        o += "{\"index\":" + std::to_string(a.index) +
             ",\"codec\":\"" + JsonEscape(a.codec) +
             "\",\"lang\":\"" + JsonEscape(a.lang) +
             "\",\"title\":\"" + JsonEscape(a.title) +
             "\",\"channels\":" + std::to_string(a.channels) +
             ",\"mode\":\"" + ModeFor(it, a.index) + "\"}";
    }
    o += "],\"subs\":[";
    for (size_t i = 0; i < it.subs.size(); i++) {
        auto& a = it.subs[i];
        if (i) o += ",";
        o += "{\"index\":" + std::to_string(a.index) +
             ",\"codec\":\"" + JsonEscape(a.codec) +
             "\",\"lang\":\"" + JsonEscape(a.lang) +
             "\",\"title\":\"" + JsonEscape(a.title) +
             "\",\"text\":" + (a.textSub ? "true" : "false") + "}";
    }
    o += "]";
    // Same-name external subtitle next to the video (path-opened
    // files only; a dropped temp copy has no neighbours).
    std::wstring sidecar = it.tempFile ? L"" : FindSidecarSubtitle(it.path);
    if (!sidecar.empty())
        o += ",\"extSub\":{\"name\":\"" +
             JsonEscape(WideToUtf8(BaseName(sidecar))) + "\"}";
    else
        o += ",\"extSub\":null";
    o += "}";
    return o;
}
static std::string PlaylistJson() {
    std::lock_guard<std::mutex> lk(g_itemsMutex);
    std::string o = "[";
    for (size_t i = 0; i < g_items.size(); i++) {
        if (i) o += ",";
        o += ItemJson(i, g_items[i]);
    }
    o += "]";
    return o;
}
static bool GetItem(size_t idx, MediaItem& copy) {
    std::lock_guard<std::mutex> lk(g_itemsMutex);
    if (idx >= g_items.size() || g_items[idx].released) return false;
    ProbeItem(g_items[idx]);
    copy = g_items[idx];
    return true;
}
// Copy without probing (upload frontier checks must stay cheap).
static bool SnapshotItem(size_t idx, MediaItem& copy) {
    std::lock_guard<std::mutex> lk(g_itemsMutex);
    if (idx >= g_items.size()) return false;
    copy = g_items[idx];
    return true;
}

// Direct file serving with Range (mode=direct).
static void ServeMedia(SOCKET s, size_t idx, const std::string& rangeHdr, bool headOnly) {
    MediaItem it;
    if (!GetItem(idx, it)) { SendText(s, 404, "Not Found", "not found", "text/plain"); return; }
    HANDLE h = CreateFileW(it.path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { SendText(s, 404, "Not Found", "not found", "text/plain"); return; }
    LARGE_INTEGER sz{}; GetFileSizeEx(h, &sz);
    long long total = sz.QuadPart;
    long long start = 0, end = total - 1;
    bool partial = false;
    if (!rangeHdr.empty()) {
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
    std::string mime = WideToUtf8(MimeOf(it.path));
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

// ---------- ffmpeg streaming ----------
static void KillItemProc(size_t idx) {
    HANDLE h = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_streamMutex);
        auto f = g_itemProc.find(idx);
        if (f != g_itemProc.end()) { h = f->second; g_itemProc.erase(f); }
    }
    if (h) {
        TerminateProcess(h, 1);
        WaitForSingleObject(h, 3000);
        CloseHandle(h);
    }
}
static void KillAllStreams() {
    std::map<size_t, HANDLE> procs;
    {
        std::lock_guard<std::mutex> lk(g_streamMutex);
        procs = g_itemProc;
        g_itemProc.clear();
    }
    for (auto& kv : procs) {
        TerminateProcess(kv.second, 1);
        WaitForSingleObject(kv.second, 3000);
        CloseHandle(kv.second);
    }
}

// ---------- update check / install (v1.1.11) ----------
// The launcher owns this, not the page: the page cannot write the
// downloaded installer, verify it, or execute it, and a browser
// fetch of versions.json would be cross-origin. The shared
// AiOpenUpdater helpers (same ones VolumeControl uses) do the
// manifest fetch, version compare, download, and SHA-256 hashing;
// its silent auto-install loop and MessageBox prompt are NOT used
// here because EasyPlayer must not interrupt playback or exit
// without the user pressing update. The page only renders state.
struct UpdateState {
    std::string state = "idle";  // idle|checking|uptodate|available|
                                 // downloading|installing|ready|error
    std::wstring latest;
    std::string error;
    long long downloaded = 0;
    long long total = 0;
    bool busy = false;
};
static UpdateState g_update;
static std::mutex g_updateMutex;
static AiOpenUpdater::ProgramUpdateInfo g_updateInfo;

static std::wstring UpdateCurrentVersion() {
    if ((g_selfTest || g_instanceTest) && !g_updateCurrentOverride.empty())
        return g_updateCurrentOverride;
    return kAppVersion;
}
static std::wstring UpdateManifestUrl() {
    if ((g_selfTest || g_instanceTest) && !g_updateManifestOverride.empty())
        return g_updateManifestOverride;
    return AiOpenUpdater::kManifestUrl;
}
static void SetUpdateState(const std::string& state,
                           const std::string& error = "") {
    {
        std::lock_guard<std::mutex> lk(g_updateMutex);
        g_update.state = state;
        g_update.error = error;
        if (state != "downloading") {
            g_update.downloaded = 0;
            g_update.total = 0;
        }
    }
    BroadcastEvent("{\"type\":\"update\"}");
}
static std::string UpdateStatusJson() {
    std::lock_guard<std::mutex> lk(g_updateMutex);
    long long pct = g_update.total > 0
        ? (g_update.downloaded * 100 / g_update.total) : 0;
    std::string o = "{\"ok\":true,\"current\":\"" +
        JsonEscape(WideToUtf8(UpdateCurrentVersion())) +
        "\",\"latest\":\"" + JsonEscape(WideToUtf8(g_update.latest)) +
        "\",\"state\":\"" + g_update.state +
        "\",\"available\":" +
        std::string(g_update.state == "available" ||
                    g_update.state == "downloading" ||
                    g_update.state == "installing" ||
                    g_update.state == "ready" ? "true" : "false") +
        ",\"busy\":" + std::string(g_update.busy ? "true" : "false") +
        ",\"downloaded\":" + std::to_string(g_update.downloaded) +
        ",\"total\":" + std::to_string(g_update.total) +
        ",\"percent\":" + std::to_string(pct) +
        ",\"error\":\"" + JsonEscape(g_update.error) + "\"}";
    return o;
}
// Same manifest shape AiOpenUpdater::CheckForUpdateSync reads, but
// with a manifest URL parameter so --selftest can point at a fake
// local versions.json. Parsing/compare/download/hash all come from
// the shared header.
static AiOpenUpdater::CheckStatus CheckUpdateSync(
        AiOpenUpdater::ProgramUpdateInfo& info) {
    std::string body;
    if (!AiOpenUpdater::detail::httpGetToString(UpdateManifestUrl(), body))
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
    if (AiOpenUpdater::detail::compareVersions(UpdateCurrentVersion(),
                                               info.version) < 0)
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
        AiOpenUpdater::CheckStatus st = CheckUpdateSync(info);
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
            // Network failure: silent. The main-bar button stays
            // hidden; only the settings window shows the error when
            // the user asked for a manual check.
            SetUpdateState("error",
                "서버에서 최신 버전 정보를 가져오지 못했습니다.");
    }).detach();
}
static void StartUpdateInstall() {
    AiOpenUpdater::ProgramUpdateInfo info;
    {
        std::lock_guard<std::mutex> lk(g_updateMutex);
        if (g_update.busy || g_update.state != "available") return;
        info = g_updateInfo;
    }
    if (info.setupUrl.empty() || info.setupSha256.empty()) {
        // No hash in the manifest means nothing to verify against:
        // refuse to download/execute rather than trusting blindly.
        SetUpdateState("error",
            "업데이트 파일 정보(다운로드 주소/해시)가 없어 중단했습니다.");
        return;
    }
    if (!BeginUpdateBusy()) return;
    SetUpdateState("downloading");
    std::thread([info]() {
        wchar_t tempDir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempDir);
        std::wstring tempFile = std::wstring(tempDir) +
            L"aiopen_easyplayer_v" + info.version + L"_Setup.exe";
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
                BroadcastEvent("{\"type\":\"update\"}");
            });
        if (!dlOk) {
            DeleteFileW(tempFile.c_str());
            EndUpdateBusy();
            SetUpdateState("error", "업데이트 파일 다운로드에 실패했습니다.");
            return;
        }
        if (actualHash != info.setupSha256) {
            // Hash mismatch: never execute, remove the bad file.
            DeleteFileW(tempFile.c_str());
            EndUpdateBusy();
            SetUpdateState("error",
                "다운로드한 파일의 무결성(SHA-256) 검증에 실패해 실행하지 않았습니다.");
            return;
        }
        if ((g_selfTest || g_instanceTest) && g_updateNoLaunch) {
            // Test hook: download+verify proven, installer not run.
            EndUpdateBusy();
            SetUpdateState("ready");
            return;
        }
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
        // Installer waits for this process (--wait-pid), then replaces
        // the files. Close the player/playlist windows and exit so
        // nothing locks EasyPlayer.exe/ffmpeg during install.
        SetUpdateState("installing");
        Sleep(600);  // let the page show the installing notice
        KillAllStreams();
        HWND playlist = FindWindowByTitle(L"재생목록", nullptr);
        if (playlist) PostMessageW(playlist, WM_CLOSE, 0, 0);
        HWND player = FindPlayerWindow();
        if (player) PostMessageW(player, WM_CLOSE, 0, 0);
        EndUpdateBusy();
        g_updateExit = true;
    }).detach();
}
// Startup + every 30 minutes, quietly. A found update only lights
// the main-bar button via the page's update-status refresh; no
// popup and nothing is downloaded until the user asks.
static void StartUpdateLoop() {
    std::thread([]() {
        Sleep(10000);
        for (;;) {
            StartUpdateCheck();
            Sleep(30 * 60 * 1000);
        }
    }).detach();
}

static std::vector<std::wstring> StreamArgs(const MediaItem& it, const std::string& mode,
                                            double startSec, int audioIdx) {
    wchar_t ss[64];
    swprintf_s(ss, L"%.3f", std::max(0.0, startSec));
    std::vector<std::wstring> a = {
        g_ffmpegPath, L"-hide_banner", L"-loglevel", L"error", L"-nostdin"};
    // Omit -ss at position 0: input seeking with stream copy drops all
    // video frames for some containers (observed: H.264 in AVI, frame=0).
    // H.264-in-AVI also ignores input seeking entirely (starts at 0 even
    // when transcoding), so that combination uses output seeking instead.
    // Output seeking decodes from the start, which is slow for long files,
    // but it is the only way to land at the requested position there.
    bool outputSeek = startSec > 0.01 && it.videoCodec == "h264" &&
                      it.formatName.find("avi") != std::string::npos;
    if (startSec > 0.01 && !outputSeek) { a.push_back(L"-ss"); a.push_back(ss); }
    a.push_back(L"-i");
    a.push_back(it.path);
    if (outputSeek) { a.push_back(L"-ss"); a.push_back(ss); }
    if (it.videoIndex >= 0) {
        a.push_back(L"-map");
        a.push_back(L"0:" + std::to_wstring(it.videoIndex));
    }
    const TrackInfo* audio = nullptr;
    for (auto& t : it.audios) if (t.index == audioIdx) audio = &t;
    if (!audio && !it.audios.empty()) {
        for (auto& t : it.audios) if (t.index == it.defaultAudio) audio = &t;
        if (!audio) audio = &it.audios[0];
    }
    if (audio) {
        a.push_back(L"-map");
        a.push_back(L"0:" + std::to_wstring(audio->index));
    }
    auto push = [&](std::initializer_list<const wchar_t*> xs) {
        for (auto x : xs) a.emplace_back(x);
    };
    // Stream copy cannot seek accurately: input seeking starts at the
    // keyframe before the target (or at 0 for long-GOP/AVI), so the
    // player's position offset would be wrong by up to a GOP length.
    // Copy modes therefore copy only from the start; a seek restart
    // transcodes the video so playback begins exactly at the target.
    bool transcodeVideo = (mode == "fullconv") ||
                          (startSec > 0.01 && it.videoIndex >= 0);
    if (mode == "remux" && !transcodeVideo) {
        push({L"-c", L"copy"});
        // AAC in MPEG-TS is ADTS; copying it into MP4 without this filter
        // makes ffmpeg fail ("Malformed AAC bitstream detected") and the
        // stream dies after the header. Safe for AAC already in MP4 too.
        if (audio && audio->codec == "aac")
            push({L"-bsf:a", L"aac_adtstoasc"});
    } else if (mode == "audioconv" && !transcodeVideo) {
        if (it.videoIndex >= 0) push({L"-c:v", L"copy"});
        if (audio) push({L"-af", L"loudnorm=I=-16:TP=-1.5:LRA=11", L"-c:a", L"aac", L"-ac", L"2", L"-b:a", L"192k", L"-ar", L"48000"});
    } else {  // fullconv, or copy mode after a seek
        if (it.videoIndex >= 0) {
            int enc = Encoder();
            bool odd = (it.width % 2 != 0) || (it.height % 2 != 0);
            if (enc == 0) {
                // CPU fallback: cap width at 1920 so realtime playback holds.
                push({L"-vf", L"scale='trunc(min(1920,iw)/2)*2':-2"});
                push({L"-c:v", L"libx264", L"-preset", L"veryfast", L"-tune", L"zerolatency",
                      L"-crf", L"21", L"-maxrate", L"16M", L"-bufsize", L"32M"});
            } else {
                if (odd) push({L"-vf", L"scale='trunc(iw/2)*2':'trunc(ih/2)*2'"});
                if (enc == 1) {
                    push({L"-c:v", L"h264_nvenc", L"-preset", L"p4", L"-cq", L"21",
                          L"-b:v", L"0", L"-maxrate", L"20M", L"-bufsize", L"40M"});
                } else if (enc == 2) {
                    push({L"-c:v", L"h264_qsv", L"-preset", L"veryfast",
                          L"-global_quality", L"21", L"-maxrate", L"20M", L"-bufsize", L"40M"});
                } else {
                    push({L"-c:v", L"h264_amf", L"-quality", L"balanced", L"-rc", L"cqp",
                          L"-qp_i", L"21", L"-qp_p", L"21"});
                }
            }
            push({L"-profile:v", L"high",
                  L"-pix_fmt", (enc == 2 ? L"nv12" : L"yuv420p"),
                  L"-g", L"60"});
        }
        if (audio) {
            if (audio->codec == "aac" || audio->codec == "mp3") {
                push({L"-c:a", L"copy"});
                if (audio->codec == "aac")
                    push({L"-bsf:a", L"aac_adtstoasc"});  // ADTS -> ASC (see remux)
            } else {
                push({L"-af", L"loudnorm=I=-16:TP=-1.5:LRA=11", L"-c:a", L"aac", L"-ac", L"2", L"-b:a", L"192k", L"-ar", L"48000"});
            }
        }
    }
    push({L"-max_muxing_queue_size", L"4096",
          L"-avoid_negative_ts", L"make_zero",
          L"-movflags", L"frag_keyframe+empty_moov+default_base_moof",
          L"-frag_duration", L"1000000",
          L"-f", L"mp4", L"pipe:1"});
    return a;
}
// While a dropped file is still being copied in the background, wait
// until the copy frontier is past the requested position (plus a
// margin) so ffmpeg does not run into the current end of file.
// Playback from the start only needs the header + a few MB, so it
// starts almost immediately; a seek beyond the frontier buffers here
// until the copy reaches it. The copy itself is local-disk speed, so
// this wait is short in practice.
static void WaitForUploadData(size_t idx, double startSec) {
    MediaItem it;
    if (!SnapshotItem(idx, it) || !it.uploading) return;
    long long t0 = (long long)GetTickCount64();
    while ((long long)GetTickCount64() - t0 < 180000) {
        MediaItem cur;
        if (!SnapshotItem(idx, cur)) return;
        if (!cur.uploading || cur.released) return;
        // Head start: 5% of the file, clamped to 1..8MB. Small files
        // must not wait for their whole copy either; the probe-retry
        // below still holds playback until the header is readable.
        long long margin = std::max<long long>(1024 * 1024,
            std::min<long long>(8LL * 1024 * 1024, cur.uploadTotal / 20));
        long long need;
        if (startSec <= 0.01) {
            need = std::min<long long>(cur.uploadTotal, margin);
        } else if (cur.duration > 0 && cur.uploadTotal > 0) {
            double frac = std::min(1.0, (startSec + 4.0) / cur.duration);
            need = std::min<long long>(cur.uploadTotal,
                (long long)(cur.uploadTotal * frac) + margin);
        } else {
            // Duration unknown yet: give the copy a short head start,
            // then try; the respawn/client-restart paths cover EOF.
            if ((long long)GetTickCount64() - t0 > 10000) return;
            need = std::min<long long>(cur.uploadTotal,
                                       cur.uploadReceived + 16LL * 1024 * 1024);
        }
        if (cur.uploadReceived >= need) {
            if (cur.probeOk) return;
            MediaItem probed;
            if (!GetItem(idx, probed)) return;
            if (probed.probeOk || !probed.uploading) return;
        }
        Sleep(100);
    }
}
// Spawn ffmpeg and pump its stdout to the socket. Conversion output is
// streamed only; it is never written to a file. Kills ffmpeg when the
// client goes away (seek restart, tab close) so no zombie conversions
// pile up. For a dropped file still being copied, output is paced to
// a few times the source bitrate so ffmpeg (via pipe backpressure)
// cannot race ahead of the copy frontier and die at the growing EOF.
static void ServeStream(SOCKET s, size_t idx, double startSec, int audioIdx) {
    MediaItem it;
    if (!GetItem(idx, it)) { SendText(s, 404, "Not Found", "not found", "text/plain"); return; }
    if (g_ffmpegPath.empty()) {
        SendText(s, 500, "Internal Server Error", "ffmpeg not found", "text/plain");
        return;
    }
    WaitForUploadData(idx, startSec);
    if (!GetItem(idx, it)) { SendText(s, 404, "Not Found", "not found", "text/plain"); return; }
    std::string mode = ModeFor(it, audioIdx);
    if (mode == "direct") mode = "remux";  // stream endpoint always goes through ffmpeg
    KillItemProc(idx);  // seek restart replaces the previous conversion

    // Output pacing while the background copy is still running.
    long long rateBytes = 0;  // 0 = unpaced
    if (it.uploading && it.duration > 0 && it.uploadTotal > 0) {
        double srcBps = (double)it.uploadTotal * 8.0 / it.duration;
        double rateBps = std::max(16e6, std::min(64e6, srcBps * 3.0));
        rateBytes = (long long)(rateBps / 8.0);
    } else if (it.uploading) {
        rateBytes = 4LL * 1024 * 1024;  // unknown bitrate: 32 Mbps pace
    }
    const long long burst = 4LL * 1024 * 1024;
    long long streamT0 = (long long)GetTickCount64();

    for (;;) {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE rd = nullptr, wr = nullptr;
        if (!CreatePipe(&rd, &wr, &sa, 0)) {
            SendText(s, 500, "Internal Server Error", "pipe failed", "text/plain");
            return;
        }
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa,
                                 OPEN_EXISTING, 0, nullptr);
        STARTUPINFOW si{}; si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = wr;
        si.hStdError = nul;
        si.hStdInput = nul;
        PROCESS_INFORMATION pi{};
        std::wstring cmd = BuildCmd(StreamArgs(it, mode, startSec, audioIdx));
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(L'\0');
        BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        CloseHandle(wr);
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        if (!ok) {
            CloseHandle(rd);
            SendText(s, 500, "Internal Server Error", "ffmpeg start failed", "text/plain");
            return;
        }
        CloseHandle(pi.hThread);
        {
            std::lock_guard<std::mutex> lk(g_streamMutex);
            g_itemProc[idx] = pi.hProcess;
        }
        // Accumulate a playable amount before sending headers. On a
        // still-growing file ffmpeg can emit only the fMP4 header and
        // then hit the copy frontier and exit; sending that would end
        // playback immediately. Instead wait for more copy and respawn
        // inside the same response until real media data exists.
        std::vector<char> buf(128 * 1024);
        std::vector<char> first;
        size_t firstNeed = (it.videoIndex >= 0) ? 65536 : 16384;
        while (first.size() < firstNeed) {
            DWORD got = 0;
            if (!ReadFile(rd, buf.data(), (DWORD)buf.size(), &got, nullptr) || got == 0)
                break;
            first.insert(first.end(), buf.data(), buf.data() + got);
        }
        bool haveFirst = first.size() >= firstNeed;
        if (!haveFirst) {
            MediaItem cur0;
            bool stillCopying = SnapshotItem(idx, cur0) && cur0.uploading &&
                                !cur0.released;
            if (!stillCopying && !first.empty())
                haveFirst = true;  // short remainder: send what exists
        }
        if (!haveFirst) {
            // ffmpeg produced nothing: on a still-growing file this is
            // usually "header/index not copied yet". Wait for more of
            // the copy and respawn inside the same response instead of
            // failing playback that a dialog-opened file would get.
            WaitForSingleObject(pi.hProcess, 3000);
            {
                std::lock_guard<std::mutex> lk(g_streamMutex);
                auto f = g_itemProc.find(idx);
                if (f != g_itemProc.end() && f->second == pi.hProcess) {
                    g_itemProc.erase(f);
                    CloseHandle(pi.hProcess);
                }
            }
            CloseHandle(rd);
            MediaItem cur;
            if (SnapshotItem(idx, cur) && cur.uploading && !cur.released &&
                (long long)GetTickCount64() - streamT0 < 180000) {
                Sleep(500);
                WaitForUploadData(idx, startSec);
                if (!GetItem(idx, it)) return;
                mode = ModeFor(it, audioIdx);
                if (mode == "direct") mode = "remux";
                continue;
            }
            SendText(s, 500, "Internal Server Error", "conversion produced no data", "text/plain");
            return;
        }
        const char* hdr =
            "HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\n"
            "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
        bool alive = SendAll(s, hdr, strlen(hdr)) &&
                     SendAll(s, first.data(), first.size());
        long long sent = (long long)first.size();
        long long pumpT0 = (long long)GetTickCount64();
        while (alive) {
            DWORD got = 0;
            if (!ReadFile(rd, buf.data(), (DWORD)buf.size(), &got, nullptr) || got == 0)
                break;
            alive = SendAll(s, buf.data(), got);
            sent += got;
            if (alive && rateBytes > 0 && sent > burst) {
                MediaItem cur;
                if (SnapshotItem(idx, cur) && cur.uploading) {
                    long long expectMs = (sent - burst) * 1000 / rateBytes;
                    long long elapsed = (long long)GetTickCount64() - pumpT0;
                    if (expectMs > elapsed)
                        Sleep((DWORD)std::min<long long>(expectMs - elapsed, 1000));
                }
            }
        }
        if (!alive) TerminateProcess(pi.hProcess, 1);  // client left: stop converting
        WaitForSingleObject(pi.hProcess, 3000);
        {
            std::lock_guard<std::mutex> lk(g_streamMutex);
            auto f = g_itemProc.find(idx);
            if (f != g_itemProc.end() && f->second == pi.hProcess) {
                g_itemProc.erase(f);
                CloseHandle(pi.hProcess);
            }
            // If another stream replaced us, KillItemProc owns the handle.
        }
        CloseHandle(rd);
        return;
    }
}
static void ServeSubtitle(SOCKET s, size_t idx, int streamIdx) {
    // Embedded subtitle extraction reads the whole file; if this is a
    // dropped file still being copied in the background, wait for the
    // copy to finish instead of extracting a truncated track.
    {
        long long t0 = (long long)GetTickCount64();
        MediaItem cur;
        while (SnapshotItem(idx, cur) && cur.uploading && !cur.released &&
               (long long)GetTickCount64() - t0 < 180000)
            Sleep(200);
    }
    MediaItem it;
    if (!GetItem(idx, it)) { SendText(s, 404, "Not Found", "not found", "text/plain"); return; }
    bool textOk = false;
    for (auto& t : it.subs) if (t.index == streamIdx && t.textSub) textOk = true;
    if (!textOk || g_ffmpegPath.empty()) {
        SendText(s, 404, "Not Found", "subtitle not available", "text/plain");
        return;
    }
    std::string out;
    std::vector<std::wstring> args = {
        g_ffmpegPath, L"-hide_banner", L"-loglevel", L"error", L"-nostdin",
        L"-i", it.path, L"-map", L"0:" + std::to_wstring(streamIdx),
        L"-f", L"webvtt", L"pipe:1"};
    int code = RunCapture(args, out, 60000);
    if (code != 0 && out.find("WEBVTT") == std::string::npos) {
        SendText(s, 500, "Internal Server Error", "subtitle extract failed", "text/plain");
        return;
    }
    SendText(s, 200, "OK", out, "text/vtt; charset=utf-8");
}

// ---------- native file open dialog ----------
static std::string OpenDialogJson() {
    if (g_selfTest) return "{\"cancelled\":true,\"selftest\":true,\"items\":[]}";
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    static wchar_t buf[65536];
    buf[0] = L'\0';
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = GetForegroundWindow();
    ofn.lpstrFilter =
        L"동영상/음악 파일\0*.mp4;*.mkv;*.webm;*.mov;*.m4v;*.avi;*.wmv;*.asf;*.ts;*.m2ts;*.mts;*.flv;*.mpg;*.mpeg;*.vob;*.divx;*.3gp;*.ogv;*.mp3;*.wav;*.ogg;*.flac;*.m4a;*.aac;*.opus;*.wma;*.mka\0"
        L"모든 파일\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 65536;
    ofn.lpstrTitle = L"EasyPlayer - 영상 파일 열기";
    ofn.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST |
                OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    std::vector<std::wstring> picked;
    if (GetOpenFileNameW(&ofn)) {
        std::wstring first = buf;
        const wchar_t* p = buf + first.size() + 1;
        if (*p == L'\0') {
            picked.push_back(first);  // single file: full path
        } else {
            while (*p) {
                std::wstring name = p;
                picked.push_back(first + L"\\" + name);
                p += name.size() + 1;
            }
        }
    }
    CoUninitialize();
    if (picked.empty()) return "{\"cancelled\":true,\"items\":[]}";
    std::string o = "{\"cancelled\":false,\"items\":[";
    bool firstOut = true;
    for (auto& path : picked) {
        if (!FileExistsW(path)) continue;
        size_t idx;
        {
            std::lock_guard<std::mutex> lk(g_itemsMutex);
            MediaItem it; it.path = path;
            g_items.push_back(it);
            idx = g_items.size() - 1;
            if (!firstOut) o += ",";
            firstOut = false;
            o += ItemJson(idx, g_items[idx]);
        }
    }
    o += "]}";
    return o;
}

// ---------- dropped-file background copy (temp files) ----------
// Temp copy lifecycle (user-visible guarantee):
// - A dropped conversion-needed file is copied to
//   %TEMP%\EasyPlayer\<token>\<n>_<name> in the background while
//   playback already runs from the growing file. The original file
//   is only read, never modified.
// - Conversion output is streamed to the player only; it is never
//   saved as a file, so converted files do not accumulate anywhere.
// - The temp copy is deleted when the file is replaced by another
//   one (/release), when the program exits (CleanupTempFiles), and
//   leftovers from a crash are removed on the next launch
//   (CleanupStaleTempDirs). At most the currently playing dropped
//   file plus queued playlist copies exist at a time.
static std::wstring TempRoot() {
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    return std::wstring(tmp) + L"EasyPlayer";
}
static std::wstring TempDir() {
    std::wstring d = TempRoot() + L"\\" + Utf8ToWide(g_token);
    SHCreateDirectoryExW(nullptr, d.c_str(), nullptr);
    return d;
}
static void DeleteTreeW(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            std::wstring p = dir + L"\\" + name;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) DeleteTreeW(p);
            else DeleteFileW(p.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}
// Remove temp copies left behind by a crashed/killed previous run.
// Only this program's own %TEMP%\EasyPlayer subfolders are touched,
// and never the running instance's folder. Called only by the primary
// instance (a second launch forwards and exits before this point, and
// --selftest bypasses the single-instance mutex so it must not clean
// up a real running player's copies).
static void CleanupStaleTempDirs() {
    std::wstring root = TempRoot();
    std::wstring mine = Utf8ToWide(g_token);
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L".." || name == mine) continue;
        std::wstring p = root + L"\\" + name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) DeleteTreeW(p);
        else DeleteFileW(p.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
static std::atomic<int> g_uploadCounter{0};
static void CleanupTempFiles() {
    DeleteTreeW(TempDir());
    RemoveDirectoryW(TempRoot().c_str());  // succeeds only if empty
}
// Create the playlist item for a dropped file before its bytes arrive,
// so playback can start immediately while the copy runs behind it.
static bool CreateUploadItem(const std::wstring& name, long long size,
                             size_t& idxOut, std::wstring& destOut) {
    std::wstring dest = TempDir() + L"\\" +
        std::to_wstring(g_uploadCounter++) + L"_" + name;
    HANDLE h = CreateFileW(dest.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    std::lock_guard<std::mutex> lk(g_itemsMutex);
    MediaItem it;
    it.path = dest;
    it.displayName = name;
    it.tempFile = true;
    it.uploading = true;
    it.uploadTotal = size;
    it.uploadReceived = 0;
    g_items.push_back(it);
    idxOut = g_items.size() - 1;
    destOut = dest;
    return true;
}
// Receive the dropped file's bytes into its temp copy, updating the
// copy frontier as they arrive. The writer shares read/delete access
// so ffprobe/ffmpeg can already read the growing file. On failure or
// cancellation the partial copy is deleted immediately.
static bool WriteUploadBody(SOCKET s, size_t idx, const std::wstring& dest,
                            const std::string& bodySoFar, long long total) {
    int rcvBuf = 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char*)&rcvBuf, sizeof(rcvBuf));
    HANDLE h = CreateFileW(dest.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE || total <= 0) {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        std::lock_guard<std::mutex> lk(g_itemsMutex);
        if (idx < g_items.size()) {
            g_items[idx].uploading = false;
            g_items[idx].uploadFailed = true;
        }
        return false;
    }
    long long remain = total;
    long long received = 0;
    bool okWrite = true;
    auto writeChunk = [&](const char* data, DWORD want) {
        DWORD written = 0;
        if (!WriteFile(h, data, want, &written, nullptr) || written != want)
            return false;
        received += want;
        remain -= want;
        std::lock_guard<std::mutex> lk(g_itemsMutex);
        if (idx < g_items.size()) g_items[idx].uploadReceived = received;
        return true;
    };
    if (!bodySoFar.empty()) {
        DWORD want = (DWORD)std::min<long long>(remain, (long long)bodySoFar.size());
        okWrite = writeChunk(bodySoFar.data(), want);
    }
    std::vector<char> chunk(1024 * 1024);
    while (okWrite && remain > 0) {
        {
            std::lock_guard<std::mutex> lk(g_itemsMutex);
            if (idx < g_items.size() &&
                (g_items[idx].uploadCancelled || g_items[idx].released))
                okWrite = false;
        }
        if (!okWrite) break;
        int want = (int)std::min<long long>(remain, (long long)chunk.size());
        int n = recv(s, chunk.data(), want, 0);
        if (n <= 0) { okWrite = false; break; }
        okWrite = writeChunk(chunk.data(), (DWORD)n);
    }
    CloseHandle(h);
    {
        std::lock_guard<std::mutex> lk(g_itemsMutex);
        if (idx < g_items.size()) {
            g_items[idx].uploading = false;
            g_items[idx].uploadDone = okWrite;
            g_items[idx].uploadFailed = !okWrite;
            if (okWrite) ResetProbe(g_items[idx]);  // exact re-probe
        }
    }
    if (!okWrite) DeleteFileW(dest.c_str());
    return okWrite;
}

// Convert an external subtitle file's bytes to WebVTT. SRT/VTT are
// decoded locally (CP949 aware); ASS/SSA/SMI go through ffmpeg.
static bool SubtitleBytesToVtt(const std::wstring& name,
                               const std::string& bytes, std::string& out) {
    std::wstring ext = ExtOf(name);
    if (ext == L".vtt") { out = DecodeSubtitleBytes(bytes); return true; }
    if (ext == L".srt") { out = SrtToVtt(DecodeSubtitleBytes(bytes)); return true; }
    if (g_ffmpegPath.empty()) return false;
    std::wstring tmp = TempDir() + L"\\subconv_" +
        std::to_wstring((long long)GetTickCount64()) + ext;
    {
        HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD written = 0;
        WriteFile(h, bytes.data(), (DWORD)bytes.size(), &written, nullptr);
        CloseHandle(h);
    }
    bool utf8 = IsValidUtf8(bytes);
    bool ok = false;
    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        std::vector<std::wstring> args = {
            g_ffmpegPath, L"-hide_banner", L"-loglevel", L"error", L"-nostdin"};
        if (!utf8) { args.push_back(L"-sub_charenc"); args.push_back(L"CP949"); }
        if (attempt == 1 && ext == L".smi") {
            args.push_back(L"-f"); args.push_back(L"sami");
        }
        args.push_back(L"-i"); args.push_back(tmp);
        args.push_back(L"-f"); args.push_back(L"webvtt");
        args.push_back(L"pipe:1");
        std::string conv;
        int code = RunCapture(args, conv, 30000);
        if (code == 0 && conv.find("WEBVTT") != std::string::npos) {
            out = conv; ok = true;
        }
    }
    DeleteFileW(tmp.c_str());
    return ok;
}
static void ServeExtSubtitle(SOCKET s, size_t idx) {
    MediaItem it;
    if (!GetItem(idx, it) || it.tempFile) {
        SendText(s, 404, "Not Found", "not found", "text/plain"); return;
    }
    std::wstring sidecar = FindSidecarSubtitle(it.path);
    if (sidecar.empty()) {
        SendText(s, 404, "Not Found", "no sidecar subtitle", "text/plain");
        return;
    }
    HANDLE h = CreateFileW(sidecar.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        SendText(s, 404, "Not Found", "not found", "text/plain"); return;
    }
    std::string bytes;
    char buf[65536]; DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0)
        bytes.append(buf, got);
    CloseHandle(h);
    std::string vtt;
    if (!SubtitleBytesToVtt(sidecar, bytes, vtt)) {
        SendText(s, 500, "Internal Server Error", "subtitle convert failed",
                 "text/plain");
        return;
    }
    SendText(s, 200, "OK", vtt, "text/vtt; charset=utf-8");
}

// ---------- request routing ----------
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
static std::string UrlDecode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size() &&
            isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            auto hex = [](char c) {
                return isdigit((unsigned char)c) ? c - '0' : tolower((unsigned char)c) - 'a' + 10;
            };
            o += (char)(hex(s[i + 1]) * 16 + hex(s[i + 2]));
            i += 2;
        } else if (s[i] == '+') o += ' ';
        else o += s[i];
    }
    return o;
}
static void HandleClient(SOCKET s) {
    std::string req;
    char buf[16384];
    size_t headerEnd = std::string::npos;
    while (headerEnd == std::string::npos && req.size() < 65536) {
        int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) { closesocket(s); return; }
        req.append(buf, (size_t)n);
        headerEnd = req.find("\r\n\r\n");
    }
    if (headerEnd == std::string::npos) { closesocket(s); return; }
    std::string method, path;
    {
        size_t sp1 = req.find(' ');
        size_t sp2 = req.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos) { closesocket(s); return; }
        method = req.substr(0, sp1);
        path = req.substr(sp1 + 1, sp2 - sp1 - 1);
    }
    // Complete the body for small requests (upload streams separately).
    if (path.find("/upload-data/") == std::string::npos &&
        path.find("/upload?") == std::string::npos) {
        long long cl = atoll(HeaderValue(req, "Content-Length").c_str());
        long long clMax = (path.find("/convert-subtitle") != std::string::npos)
                              ? 8388608 : 1048576;
        while (cl > 0 && cl <= clMax &&
               (long long)(req.size() - (headerEnd + 4)) < cl) {
            int n = recv(s, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, (size_t)n);
        }
    }
    std::map<std::string, std::string> query;
    size_t q = path.find('?');
    if (q != std::string::npos) {
        std::string qs = path.substr(q + 1);
        path = path.substr(0, q);
        size_t pos = 0;
        while (pos < qs.size()) {
            size_t amp = qs.find('&', pos);
            std::string pair = qs.substr(pos, amp == std::string::npos ? amp : amp - pos);
            size_t eq = pair.find('=');
            if (eq != std::string::npos)
                query[UrlDecode(pair.substr(0, eq))] = UrlDecode(pair.substr(eq + 1));
            if (amp == std::string::npos) break;
            pos = amp + 1;
        }
    }
    std::string prefix = "/" + g_token;
    if (path.rfind(prefix, 0) != 0) {
        SendText(s, 403, "Forbidden", "forbidden", "text/plain");
        closesocket(s); return;
    }
    std::string sub = path.substr(prefix.size());
    if (sub.empty()) sub = "/";
    bool headOnly = (method == "HEAD");
    std::string bodySoFar = req.substr(headerEnd + 4);

    if (sub == "/" || sub == "/index.html") {
        char hdr[256];
        snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                 "Content-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                 strlen(kPlayerHtml));
        SendAll(s, hdr, strlen(hdr));
        if (!headOnly) SendAll(s, kPlayerHtml, strlen(kPlayerHtml));
    } else if (sub == "/playlist.json") {
        SendText(s, 200, "OK", PlaylistJson(), "application/json; charset=utf-8");
    } else if (sub == "/heartbeat") {
        g_lastBeat = (long long)GetTickCount64();
        g_byeAt = 0;
        SendText(s, 200, "OK", "ok", "text/plain");
    } else if (sub == "/bye") {
        if (g_byeAt == 0) g_byeAt = (long long)GetTickCount64();
        SendText(s, 200, "OK", "bye", "text/plain");
    } else if (sub == "/events") {
        if (method != "GET") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            DWORD timeout = 2000;
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout));
            const char* hdr =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
            if (SendAll(s, hdr, strlen(hdr))) {
                {
                    std::lock_guard<std::mutex> lk(g_eventMutex);
                    g_eventClients.push_back(s);
                }
                for (;;) {
                    Sleep(15000);
                    std::lock_guard<std::mutex> lk(g_eventMutex);
                    if (!SendAll(s, ": ping\n\n", 8)) break;
                }
                std::lock_guard<std::mutex> lk(g_eventMutex);
                g_eventClients.erase(
                    std::remove(g_eventClients.begin(), g_eventClients.end(), s),
                    g_eventClients.end());
            }
        }
    } else if (sub == "/open-paths") {
        // A second launch forwards files here instead of opening a new window.
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            Json root;
            long long firstIdx = -1;
            if (JsonParser(bodySoFar).Parse(root)) {
                const Json* paths = root.Get("paths");
                if (paths && paths->type == Json::Arr) {
                    std::lock_guard<std::mutex> lk(g_itemsMutex);
                    for (const Json& p : paths->arr) {
                        if (p.type != Json::Str) continue;
                        std::wstring path = Utf8ToWide(p.str);
                        if (!IsMediaExt(path) || !FileExistsW(path)) continue;
                        if (firstIdx < 0) firstIdx = (long long)g_items.size();
                        MediaItem it; it.path = path;
                        g_items.push_back(it);
                    }
                }
            }
            if (firstIdx >= 0) {
                BroadcastEvent("{\"type\":\"play\",\"index\":" +
                               std::to_string(firstIdx) + "}");
                long long now = (long long)GetTickCount64();
                if (!g_selfTest && !g_instanceTest &&
                    now - g_lastBeat.load() > 10000) {
                    LaunchChromeWindow((int)firstIdx);  // page was closed
                } else {
                    BringPlayerWindowToFront();
                }
                SendText(s, 200, "OK",
                         "{\"ok\":true,\"index\":" + std::to_string(firstIdx) + "}",
                         "application/json; charset=utf-8");
            } else {
                SendText(s, 400, "Bad Request", "{\"ok\":false}",
                         "application/json; charset=utf-8");
            }
        }
    } else if (sub == "/focus") {
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            long long now = (long long)GetTickCount64();
            if (!g_selfTest && !g_instanceTest &&
                now - g_lastBeat.load() > 10000) {
                LaunchChromeWindow();
            } else {
                BringPlayerWindowToFront();
            }
            SendText(s, 200, "OK", "{\"ok\":true}", "application/json; charset=utf-8");
        }
    } else if (sub == "/file-assoc") {
        if (method == "GET") {
            std::string o = "{\"registered\":";
            o += IsFileAssocRegistered() ? "true" : "false";
            o += ",\"consented\":";
            o += (ReadAssocConsent() == 1) ? "true" : "false";
            o += "}";
            SendText(s, 200, "OK", o, "application/json; charset=utf-8");
        } else if (method == "POST") {
            // Only reachable from the settings toggle in the player page:
            // the user explicitly turning file association on or off.
            Json root;
            bool enabled = false, parsed = false;
            if (JsonParser(bodySoFar).Parse(root)) {
                const Json* e = root.Get("enabled");
                if (e && e->type == Json::Bool) { enabled = e->b; parsed = true; }
            }
            if (!parsed) {
                SendText(s, 400, "Bad Request", "{\"ok\":false}",
                         "application/json; charset=utf-8");
            } else {
                if (enabled) { RegisterFileAssoc(); WriteAssocConsent(true); }
                else { UnregisterFileAssoc(); WriteAssocConsent(false); }
                std::string o = "{\"ok\":true,\"registered\":";
                o += IsFileAssocRegistered() ? "true" : "false";
                o += ",\"consented\":";
                o += enabled ? "true" : "false";
                o += "}";
                SendText(s, 200, "OK", o, "application/json; charset=utf-8");
            }
        } else {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        }
    } else if (sub == "/playlist") {
        char hdr[256];
        snprintf(hdr, sizeof(hdr),
                 "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                 "Content-Length: %zu\r\nCache-Control: no-store\r\n"
                 "Connection: close\r\n\r\n",
                 strlen(kPlaylistHtml));
        SendAll(s, hdr, strlen(hdr));
        if (!headOnly) SendAll(s, kPlaylistHtml, strlen(kPlaylistHtml));
    } else if (sub == "/playlist-state") {
        if (method == "GET") {
            std::string state;
            {
                std::lock_guard<std::mutex> lk(g_playlistStateMutex);
                state = g_playlistState;
            }
            SendText(s, 200, "OK", state, "application/json; charset=utf-8");
        } else if (method == "POST") {
            Json root;
            if (!JsonParser(bodySoFar).Parse(root) || !root.Get("items")) {
                SendText(s, 400, "Bad Request", "{\"ok\":false}",
                         "application/json; charset=utf-8");
            } else {
                {
                    std::lock_guard<std::mutex> lk(g_playlistStateMutex);
                    g_playlistState = bodySoFar;
                }
                BroadcastEvent("{\"type\":\"playlist\"}");
                SendText(s, 200, "OK", "{\"ok\":true}",
                         "application/json; charset=utf-8");
            }
        } else {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        }
    } else if (sub == "/playlist-play") {
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            Json root;
            long long pos = -1;
            if (JsonParser(bodySoFar).Parse(root)) pos = (long long)root.N("pos", -1);
            if (pos < 0) {
                SendText(s, 400, "Bad Request", "{\"ok\":false}",
                         "application/json; charset=utf-8");
            } else {
                BroadcastEvent("{\"type\":\"play-pos\",\"pos\":" +
                               std::to_string(pos) + "}");
                BringPlayerWindowToFront();
                SendText(s, 200, "OK", "{\"ok\":true}",
                         "application/json; charset=utf-8");
            }
        }
    } else if (sub == "/open-playlist") {
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else if (g_selfTest || g_instanceTest) {
            SendText(s, 200, "OK", "{\"ok\":true,\"selftest\":true}",
                     "application/json; charset=utf-8");
        } else if (OpenPlaylistWindow()) {
            SendText(s, 200, "OK", "{\"ok\":true}",
                     "application/json; charset=utf-8");
        } else {
            SendText(s, 500, "Internal Server Error", "{\"ok\":false}",
                     "application/json; charset=utf-8");
        }
    } else if (sub == "/magnet-state") {
        if (method != "GET") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            SendText(s, 200, "OK", MagnetStateJson(),
                     "application/json; charset=utf-8");
        }
    } else if (sub == "/move-window") {
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            Json root;
            long long dx = 0, dy = 0;
            if (JsonParser(bodySoFar).Parse(root)) {
                dx = (long long)root.N("dx", 0);
                dy = (long long)root.N("dy", 0);
            }
            dx = std::max<long long>(-2000, std::min<long long>(2000, dx));
            dy = std::max<long long>(-2000, std::min<long long>(2000, dy));
            bool moved = MovePlayerWindow((int)dx, (int)dy);
            SendText(s, 200, "OK",
                     "{\"ok\":true,\"moved\":" +
                     std::string(moved ? "true" : "false") +
                     ",\"dx\":" + std::to_string(dx) +
                     ",\"dy\":" + std::to_string(dy) + "}",
                     "application/json; charset=utf-8");
        }
    } else if (sub == "/fullscreen-state") {
        if (method != "GET") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            bool active;
            {
                std::lock_guard<std::mutex> lk(g_magnet.m);
                active = g_fs.active;
            }
            SendText(s, 200, "OK",
                     "{\"ok\":true,\"fullscreen\":" +
                     std::string(active ? "true" : "false") + "}",
                     "application/json; charset=utf-8");
        }
    } else if (sub == "/toggle-fullscreen") {
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else if (g_selfTest || g_instanceTest) {
            SendText(s, 200, "OK",
                     "{\"ok\":true,\"fullscreen\":false,\"selftest\":true}",
                     "application/json; charset=utf-8");
        } else {
            Json root;
            double iw = 0, ih = 0, ow = 0, oh = 0, dpr = 1;
            if (JsonParser(bodySoFar).Parse(root)) {
                iw = root.N("iw", 0); ih = root.N("ih", 0);
                ow = root.N("ow", 0); oh = root.N("oh", 0);
                dpr = root.N("dpr", 1);
            }
            bool nowFs = false;
            if (ToggleBorderlessFullscreen(iw, ih, ow, oh, dpr, nowFs)) {
                SendText(s, 200, "OK",
                         "{\"ok\":true,\"fullscreen\":" +
                         std::string(nowFs ? "true" : "false") + "}",
                         "application/json; charset=utf-8");
            } else {
                SendText(s, 500, "Internal Server Error",
                         "{\"ok\":false}",
                         "application/json; charset=utf-8");
            }
        }
    } else if (sub.rfind("/ext-subtitle/", 0) == 0) {
        size_t idx = (size_t)strtoull(sub.c_str() + 14, nullptr, 10);
        ServeExtSubtitle(s, idx);
    } else if (sub == "/convert-subtitle") {
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            std::wstring name = BaseName(Utf8ToWide(query["name"]));
            std::string vtt;
            if (name.empty() || !IsSidecarExt(ExtOf(name)) ||
                !SubtitleBytesToVtt(name, bodySoFar, vtt)) {
                SendText(s, 400, "Bad Request", "subtitle convert failed",
                         "text/plain");
            } else {
                SendText(s, 200, "OK", vtt, "text/vtt; charset=utf-8");
            }
        }
    } else if (sub == "/update-status") {
        if (method != "GET") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            SendText(s, 200, "OK", UpdateStatusJson(),
                     "application/json; charset=utf-8");
        }
    } else if (sub == "/update-check") {
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            StartUpdateCheck();
            SendText(s, 200, "OK", UpdateStatusJson(),
                     "application/json; charset=utf-8");
        }
    } else if (sub == "/update-install") {
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            StartUpdateInstall();
            SendText(s, 200, "OK", UpdateStatusJson(),
                     "application/json; charset=utf-8");
        }
    } else if (sub == "/open-caption-settings") {
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else if (OpenCaptionSettings()) {
            SendText(s, 200, "OK", "{\"ok\":true}", "application/json; charset=utf-8");
        } else {
            SendText(s, 500, "Internal Server Error", "{\"ok\":false}",
                     "application/json; charset=utf-8");
        }
    } else if (sub == "/open-dialog") {
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            SendText(s, 200, "OK", OpenDialogJson(), "application/json; charset=utf-8");
        }
    } else if (sub == "/upload-begin") {
        // Dropped file: create the item first so the page can start
        // playback immediately; bytes follow on /upload-data/<idx>
        // in the background. Same immediate-play behavior as opening
        // via the dialog or Explorer.
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            Json root;
            std::wstring name;
            long long size = 0;
            if (JsonParser(bodySoFar).Parse(root)) {
                name = BaseName(Utf8ToWide(root.S("name")));
                size = (long long)root.N("size", 0);
            }
            size_t idx = 0;
            std::wstring dest;
            if (name.empty() || !IsMediaExt(name) || size <= 0 ||
                !CreateUploadItem(name, size, idx, dest)) {
                SendText(s, 400, "Bad Request", "{\"ok\":false}",
                         "application/json; charset=utf-8");
            } else {
                std::string o;
                {
                    std::lock_guard<std::mutex> lk(g_itemsMutex);
                    o = "{\"item\":" + ItemJson(idx, g_items[idx]) + "}";
                }
                SendText(s, 200, "OK", o, "application/json; charset=utf-8");
            }
        }
    } else if (sub.rfind("/upload-data/", 0) == 0) {
        size_t idx = (size_t)strtoull(sub.c_str() + 13, nullptr, 10);
        MediaItem it;
        if (method != "POST" || !SnapshotItem(idx, it) || !it.tempFile ||
            !it.uploading || it.released) {
            SendText(s, 400, "Bad Request", "{\"ok\":false}",
                     "application/json; charset=utf-8");
            shutdown(s, SD_SEND); closesocket(s); return;
        }
        long long total = atoll(HeaderValue(req, "Content-Length").c_str());
        if (!WriteUploadBody(s, idx, it.path, bodySoFar, total)) {
            SendText(s, 500, "Internal Server Error", "{\"ok\":false}",
                     "application/json; charset=utf-8");
            shutdown(s, SD_SEND); closesocket(s); return;
        }
        std::string o;
        {
            std::lock_guard<std::mutex> lk(g_itemsMutex);
            o = "{\"item\":" + ItemJson(idx, g_items[idx]) + "}";
        }
        SendText(s, 200, "OK", o, "application/json; charset=utf-8");
    } else if (sub.rfind("/item/", 0) == 0) {
        size_t idx = (size_t)strtoull(sub.c_str() + 6, nullptr, 10);
        std::string o;
        {
            std::lock_guard<std::mutex> lk(g_itemsMutex);
            if (idx >= g_items.size()) {
                SendText(s, 404, "Not Found", "{\"ok\":false}",
                         "application/json; charset=utf-8");
                shutdown(s, SD_SEND); closesocket(s); return;
            }
            o = "{\"item\":" + ItemJson(idx, g_items[idx]) + "}";
        }
        SendText(s, 200, "OK", o, "application/json; charset=utf-8");
    } else if (sub.rfind("/release/", 0) == 0) {
        // The file was replaced by another one: delete its temp copy
        // now instead of letting copies accumulate until exit.
        size_t idx = (size_t)strtoull(sub.c_str() + 9, nullptr, 10);
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            KillItemProc(idx);
            std::wstring path;
            bool delNow = false;
            {
                std::lock_guard<std::mutex> lk(g_itemsMutex);
                if (idx < g_items.size()) {
                    g_items[idx].released = true;
                    g_items[idx].uploadCancelled = true;
                    path = g_items[idx].path;
                    delNow = g_items[idx].tempFile && !g_items[idx].uploading;
                }
            }
            // If the copy is still running, WriteUploadBody sees the
            // cancellation and deletes the partial file itself.
            if (delNow) DeleteFileW(path.c_str());
            SendText(s, 200, "OK", "{\"ok\":true}", "application/json; charset=utf-8");
        }
    } else if (sub == "/upload") {
        // Legacy single-request upload (kept for tools/verify.py
        // regressions); the player page uses upload-begin/data.
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
            shutdown(s, SD_SEND); closesocket(s); return;
        }
        std::wstring name = BaseName(Utf8ToWide(query["name"]));
        long long total = atoll(HeaderValue(req, "Content-Length").c_str());
        size_t idx = 0;
        std::wstring dest;
        if (name.empty() || !IsMediaExt(name) || total <= 0 ||
            !CreateUploadItem(name, total, idx, dest)) {
            SendText(s, 400, "Bad Request", "bad file name", "text/plain");
            shutdown(s, SD_SEND); closesocket(s); return;
        }
        if (!WriteUploadBody(s, idx, dest, bodySoFar, total)) {
            SendText(s, 500, "Internal Server Error", "upload failed", "text/plain");
            shutdown(s, SD_SEND); closesocket(s); return;
        }
        std::string o;
        {
            std::lock_guard<std::mutex> lk(g_itemsMutex);
            o = "{\"item\":" + ItemJson(idx, g_items[idx]) + "}";
        }
        SendText(s, 200, "OK", o, "application/json; charset=utf-8");
    } else if (sub.rfind("/media/", 0) == 0) {
        size_t idx = (size_t)strtoull(sub.c_str() + 7, nullptr, 10);
        ServeMedia(s, idx, HeaderValue(req, "Range"), headOnly);
    } else if (sub.rfind("/stream/", 0) == 0) {
        size_t idx = (size_t)strtoull(sub.c_str() + 8, nullptr, 10);
        double t = query.count("t") ? atof(query["t"].c_str()) : 0;
        int a = query.count("a") ? atoi(query["a"].c_str()) : -1;
        if (headOnly) {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
        } else {
            ServeStream(s, idx, t, a);
        }
    } else if (sub.rfind("/subtitle/", 0) == 0) {
        // /subtitle/<item>/<stream>
        std::string rest = sub.substr(10);
        size_t slash = rest.find('/');
        size_t idx = (size_t)strtoull(rest.c_str(), nullptr, 10);
        int streamIdx = (slash == std::string::npos)
                            ? -1 : atoi(rest.c_str() + slash + 1);
        ServeSubtitle(s, idx, streamIdx);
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
    addr.sin_port = 0;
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


// ---------- single instance ----------
// One player window only. A second launch forwards its files to the
// running instance (which plays the first one immediately) and exits.
// The running instance publishes port/token/pid in instance.json under
// the per-user app data folder; the token keeps other local pages out.
static std::wstring InstanceInfoPath() {
    return AppDataDir() + L"\\instance.json";
}
static void WriteInstanceInfo() {
    SHCreateDirectoryExW(nullptr, AppDataDir().c_str(), nullptr);
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "{\"port\":%d,\"token\":\"%s\",\"pid\":%lu}\n",
                     g_port, g_token.c_str(), GetCurrentProcessId());
    HANDLE h = CreateFileW(InstanceInfoPath().c_str(), GENERIC_WRITE, 0,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, buf, (DWORD)n, &written, nullptr);
        CloseHandle(h);
    }
}
static bool ReadInstanceInfo(int& port, std::string& token, DWORD& pid) {
    HANDLE h = CreateFileW(InstanceInfoPath().c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[512] = {}; DWORD got = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);
    Json root;
    if (!JsonParser(std::string(buf, got)).Parse(root)) return false;
    port = (int)root.N("port", 0);
    token = root.S("token");
    pid = (DWORD)root.N("pid", 0);
    return port > 0 && !token.empty() && pid != 0;
}
static void DeleteInstanceInfoIfMine() {
    int port; std::string token; DWORD pid;
    if (ReadInstanceInfo(port, token, pid) && pid == GetCurrentProcessId())
        DeleteFileW(InstanceInfoPath().c_str());
}
static bool PidAlive(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD code = 0;
    bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
}
static bool PostToPrimary(int port, const std::string& token,
                          const std::string& sub, const std::string& body) {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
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
        std::string req = "POST /" + token + sub + " HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\nContent-Type: application/json\r\n"
            "Content-Length: " + std::to_string(body.size()) +
            "\r\nConnection: close\r\n\r\n" + body;
        if (SendAll(s, req.data(), req.size())) {
            char buf[512];
            int n = recv(s, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                buf[n] = '\0';
                ok = strstr(buf, " 200 ") != nullptr;
            }
        }
    }
    closesocket(s);
    return ok;
}
static bool ForwardToPrimary(const std::vector<std::wstring>& files) {
    std::string sub, body;
    if (files.empty()) {
        sub = "/focus"; body = "{}";
    } else {
        sub = "/open-paths";
        body = "{\"paths\":[";
        for (size_t i = 0; i < files.size(); i++) {
            if (i) body += ",";
            body += "\"" + JsonEscape(WideToUtf8(files[i])) + "\"";
        }
        body += "]}";
    }
    // The primary may still be starting (mutex taken, server not up yet),
    // or instance.json may be stale from a crashed run. Wait briefly.
    for (int i = 0; i < 25; i++) {
        int port; std::string token; DWORD pid;
        if (ReadInstanceInfo(port, token, pid) && PidAlive(pid) &&
            pid != GetCurrentProcessId()) {
            if (PostToPrimary(port, token, sub, body)) return true;
        }
        Sleep(200);
    }
    return false;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> files;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        // easyinstall calls "<exe> --register" during install. File
        // association must NOT be registered then (user decision): it is
        // a settings toggle the user turns on explicitly. No-op, exit
        // immediately, no window/server. This also fixes the installer
        // showing two player windows (register instance + launch).
        if (a == L"--register") return 0;
        // Uninstall cleanup: remove only EasyPlayer's own association
        // entries and the consent marker. No window.
        if (a == L"--unregister") {
            UnregisterFileAssoc();
            DeleteFileW(AssocConsentPath().c_str());
            return 0;
        }
        if (a == L"--selftest") { g_selfTest = true; continue; }
        if (a == L"--instance-test") { g_instanceTest = true; continue; }
        if (a == L"--magnet-test") { g_magnetTest = true; continue; }
        if (a.rfind(L"--update-manifest=", 0) == 0) {
            g_updateManifestOverride = a.substr(18); continue;
        }
        if (a.rfind(L"--update-current=", 0) == 0) {
            g_updateCurrentOverride = a.substr(17); continue;
        }
        if (a == L"--update-no-launch") { g_updateNoLaunch = true; continue; }
        if (a.rfind(L"--selftest-info=", 0) == 0) {
            if (!g_instanceTest) g_selfTest = true;
            g_selfTestInfoPath = a.substr(16);
            continue;
        }
        if (a.rfind(L"--", 0) == 0) continue;  // unknown switch: never a file
        if (IsMediaExt(a) && FileExistsW(a)) files.push_back(a);
    }

    // Enforce the saved file-association choice (default: off, and clean
    // up entries older versions registered automatically). Test modes
    // must not touch the user's registry.
    if (!g_selfTest && !g_instanceTest) ApplyFileAssocChoiceOnStartup();

    // Single instance: forward files to the running player and exit.
    HANDLE instanceMutex = nullptr;
    bool isPrimary = true;
    if (!g_selfTest) {
        instanceMutex = CreateMutexW(nullptr, FALSE,
                                     L"Local\\EasyPlayer.SingleInstance");
        if (instanceMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            AllowSetForegroundWindow(ASFW_ANY);
            if (ForwardToPrimary(files)) return 0;
            // Running instance is hung/stale: fall through and open our
            // own window rather than dropping the file on the floor.
            isPrimary = false;
        }
    }
    for (auto& f : files) {
        MediaItem it; it.path = f;
        g_items.push_back(it);
    }

    g_chromePath = FindChrome();
    g_profileDir = ProfileDir();
    g_ffmpegPath = FindTool(L"ffmpeg.exe");
    g_ffprobePath = FindTool(L"ffprobe.exe");
    g_token = MakeToken();
    if (isPrimary && !g_selfTest) CleanupStaleTempDirs();
    if (!g_ffmpegPath.empty())
        std::thread(DetectEncoder).detach();  // warm up HW encoder choice
    int port = 0;
    SOCKET server = StartServer(port);
    if (server == INVALID_SOCKET) {
        if (!g_selfTest && !g_instanceTest)
            MessageBoxW(nullptr, L"로컬 서버를 시작하지 못했습니다.",
                        L"EasyPlayer", MB_OK | MB_ICONERROR);
        return 1;
    }
    g_port = port;
    if (isPrimary && !g_selfTest) WriteInstanceInfo();
    long long startTick = (long long)GetTickCount64();
    g_lastBeat = startTick;

    if (g_selfTest || g_instanceTest) {
        AttachConsole(ATTACH_PARENT_PROCESS);
        FILE* f = nullptr;
        freopen_s(&f, "CONOUT$", "w", stdout);
        printf("PORT=%d TOKEN=%s\n", port, g_token.c_str());
        fflush(stdout);
        if (!g_selfTestInfoPath.empty()) {
            HANDLE h = CreateFileW(g_selfTestInfoPath.c_str(), GENERIC_WRITE, 0,
                                   nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                char line[512];
                int n = snprintf(line, sizeof(line),
                                 "PORT=%d TOKEN=%s\nFFMPEG=%s\nFFPROBE=%s\n",
                                 port, g_token.c_str(),
                                 WideToUtf8(g_ffmpegPath).c_str(),
                                 WideToUtf8(g_ffprobePath).c_str());
                DWORD written = 0;
                WriteFile(h, line, (DWORD)n, &written, nullptr);
                CloseHandle(h);
            }
        }
    } else {
        if (g_chromePath.empty()) {
            MessageBoxW(nullptr,
                L"Google Chrome을 찾을 수 없습니다.\n\n"
                L"EasyPlayer는 크롬의 실시간 자막/실시간 번역 기능으로 자동 번역 자막을 띄웁니다.\n"
                L"먼저 Google Chrome을 설치한 뒤 다시 실행해 주세요.\n"
                L"(https://www.google.com/chrome)",
                L"EasyPlayer - 크롬이 필요합니다", MB_OK | MB_ICONWARNING);
            if (isPrimary) DeleteInstanceInfoIfMine();
            return 2;
        }
        if (!LaunchChromeWindow()) {
            MessageBoxW(nullptr, L"크롬을 실행하지 못했습니다.",
                        L"EasyPlayer", MB_OK | MB_ICONERROR);
            if (isPrimary) DeleteInstanceInfoIfMine();
            return 3;
        }
    }

    if (!g_selfTest && !g_instanceTest && isPrimary) StartUpdateLoop();
    if ((isPrimary && !g_selfTest && !g_instanceTest) || g_magnetTest)
        EnsureMagnetThread();
    if (isPrimary && !g_selfTest && !g_instanceTest)
        std::thread(FixOffscreenTitleBar).detach();

    // Lifetime: page heartbeat every 5s. Exit when the page is gone.
    for (;;) {
        Sleep(500);
        long long now = (long long)GetTickCount64();
        long long bye = g_byeAt.load();
        if (g_updateExit.load()) break;
        if (bye != 0 && now - bye > 3000) break;
        if (now - startTick > 60000 && now - g_lastBeat.load() > 45000) break;
        if ((g_selfTest || g_instanceTest) && now - startTick > 600000) break;
    }
    RestoreBorderlessForExit();
    KillAllStreams();
    CleanupTempFiles();
    if (isPrimary && !g_selfTest) DeleteInstanceInfoIfMine();
    if (instanceMutex) CloseHandle(instanceMutex);
    closesocket(server);
    WSACleanup();
    return 0;
}
