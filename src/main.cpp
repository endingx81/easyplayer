// EasyPlayer v1.1.2
// Native launcher: local HTTP server + real Google Chrome in --app mode
// with a dedicated profile, so Chrome Live Caption + Live Translate
// shows auto-translated captions inside the player window.
//
// v1.1.0: bundled ffmpeg/ffprobe. Files Chrome cannot play directly are
// remuxed or transcoded on the fly to fragmented MP4, so (almost) any
// video file plays: AC3/DTS audio, HEVC, AVI/WMV/TS/FLV, ProRes, ...
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wincrypt.h>
#include <shlobj.h>
#include <shellapi.h>
#include <commdlg.h>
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

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "comdlg32.lib")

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
    bool tempFile = false;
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
static void ProbeItem(MediaItem& it) {
    if (it.probed) return;
    it.probed = true;
    if (g_ffprobePath.empty()) return;
    std::string out;
    std::vector<std::wstring> args = {
        g_ffprobePath, L"-v", L"error",
        L"-show_entries",
        L"format=duration,format_name:stream=index,codec_type,codec_name,width,height,channels,pix_fmt,duration:stream_tags=language,title:stream_disposition=default,attached_pic",
        L"-of", L"json", L"--", it.path};
    int code = RunCapture(args, out, 20000);
    if (code != 0 || out.empty()) return;
    Json root;
    if (!JsonParser(out).Parse(root)) return;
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
        L" --autoplay-policy=no-user-gesture-required";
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
static BOOL CALLBACK FindPlayerWindowProc(HWND hwnd, LPARAM lp) {
    if (!IsWindowVisible(hwnd)) return TRUE;
    wchar_t title[512] = {};
    GetWindowTextW(hwnd, title, 512);
    if (wcsstr(title, L"EasyPlayer") != nullptr) {
        *(HWND*)lp = hwnd;
        return FALSE;
    }
    return TRUE;
}
static void BringPlayerWindowToFront() {
    HWND hwnd = nullptr;
    EnumWindows(FindPlayerWindowProc, (LPARAM)&hwnd);
    if (!hwnd) return;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
}
// Opens a normal Chrome window with the SAME dedicated profile at the one
// fixed caption-settings page. URL is hard-coded on purpose.
static bool OpenCaptionSettings() {
    long long now = (long long)GetTickCount64();
    long long last = g_lastSettingsOpen.load();
    if (last != 0 && now - last < 2000) return true;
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
    o += ",\"name\":\"" + JsonEscape(WideToUtf8(BaseName(it.path))) + "\"";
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
    o += "]}";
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
    if (idx >= g_items.size()) return false;
    ProbeItem(g_items[idx]);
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
        if (audio) push({L"-c:a", L"aac", L"-ac", L"2", L"-b:a", L"192k", L"-ar", L"48000"});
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
                push({L"-c:a", L"aac", L"-ac", L"2", L"-b:a", L"192k", L"-ar", L"48000"});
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
// Spawn ffmpeg and pump its stdout to the socket. Kills ffmpeg when the
// client goes away (seek restart, tab close) so no zombie conversions pile up.
static void ServeStream(SOCKET s, size_t idx, double startSec, int audioIdx) {
    MediaItem it;
    if (!GetItem(idx, it)) { SendText(s, 404, "Not Found", "not found", "text/plain"); return; }
    if (g_ffmpegPath.empty()) {
        SendText(s, 500, "Internal Server Error", "ffmpeg not found", "text/plain");
        return;
    }
    std::string mode = ModeFor(it, audioIdx);
    if (mode == "direct") mode = "remux";  // stream endpoint always goes through ffmpeg
    KillItemProc(idx);  // seek restart replaces the previous conversion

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
    const char* hdr =
        "HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    bool alive = SendAll(s, hdr, strlen(hdr));
    std::vector<char> buf(128 * 1024);
    while (alive) {
        DWORD got = 0;
        if (!ReadFile(rd, buf.data(), (DWORD)buf.size(), &got, nullptr) || got == 0)
            break;
        alive = SendAll(s, buf.data(), got);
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
}
static void ServeSubtitle(SOCKET s, size_t idx, int streamIdx) {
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

// ---------- upload (drag & drop of files that need conversion) ----------
static std::wstring TempDir() {
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring d = std::wstring(tmp) + L"EasyPlayer\\" + Utf8ToWide(g_token);
    SHCreateDirectoryExW(nullptr, d.c_str(), nullptr);
    return d;
}
static std::atomic<int> g_uploadCounter{0};
static void CleanupTempFiles() {
    std::vector<std::wstring> temps;
    {
        std::lock_guard<std::mutex> lk(g_itemsMutex);
        for (auto& it : g_items) if (it.tempFile) temps.push_back(it.path);
    }
    for (auto& p : temps) DeleteFileW(p.c_str());
    RemoveDirectoryW(TempDir().c_str());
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
    if (path.find("/upload") == std::string::npos) {
        long long cl = atoll(HeaderValue(req, "Content-Length").c_str());
        while (cl > 0 && cl <= 1048576 &&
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
    } else if (sub == "/upload") {
        if (method != "POST") {
            SendText(s, 405, "Method Not Allowed", "method not allowed", "text/plain");
            shutdown(s, SD_SEND); closesocket(s); return;
        }
        std::wstring name = BaseName(Utf8ToWide(query["name"]));
        if (name.empty() || !IsMediaExt(name)) {
            SendText(s, 400, "Bad Request", "bad file name", "text/plain");
            shutdown(s, SD_SEND); closesocket(s); return;
        }
        long long total = atoll(HeaderValue(req, "Content-Length").c_str());
        std::wstring dest = TempDir() + L"\\" +
            std::to_wstring(g_uploadCounter++) + L"_" + name;
        int rcvBuf = 1024 * 1024;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char*)&rcvBuf, sizeof(rcvBuf));
        HANDLE h = CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                               nullptr);
        if (h == INVALID_HANDLE_VALUE || total <= 0) {
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            SendText(s, 500, "Internal Server Error", "temp file failed", "text/plain");
            shutdown(s, SD_SEND); closesocket(s); return;
        }
        long long remain = total;
        bool okWrite = true;
        if (!bodySoFar.empty()) {
            DWORD written = 0;
            DWORD want = (DWORD)std::min<long long>(remain, (long long)bodySoFar.size());
            okWrite = WriteFile(h, bodySoFar.data(), want, &written, nullptr) &&
                      written == want;
            remain -= want;
        }
        std::vector<char> chunk(1024 * 1024);
        while (okWrite && remain > 0) {
            int want = (int)std::min<long long>(remain, (long long)chunk.size());
            int n = recv(s, chunk.data(), want, 0);
            if (n <= 0) { okWrite = false; break; }
            DWORD written = 0;
            okWrite = WriteFile(h, chunk.data(), (DWORD)n, &written, nullptr) &&
                      written == (DWORD)n;
            remain -= n;
        }
        CloseHandle(h);
        if (!okWrite) {
            DeleteFileW(dest.c_str());
            SendText(s, 500, "Internal Server Error", "upload failed", "text/plain");
            shutdown(s, SD_SEND); closesocket(s); return;
        }
        std::string o;
        {
            std::lock_guard<std::mutex> lk(g_itemsMutex);
            MediaItem it; it.path = dest; it.tempFile = true;
            g_items.push_back(it);
            o = "{\"item\":" + ItemJson(g_items.size() - 1, g_items.back()) + "}";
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

    // Lifetime: page heartbeat every 5s. Exit when the page is gone.
    for (;;) {
        Sleep(500);
        long long now = (long long)GetTickCount64();
        long long bye = g_byeAt.load();
        if (bye != 0 && now - bye > 3000) break;
        if (now - startTick > 60000 && now - g_lastBeat.load() > 45000) break;
        if ((g_selfTest || g_instanceTest) && now - startTick > 600000) break;
    }
    KillAllStreams();
    CleanupTempFiles();
    if (isPrimary && !g_selfTest) DeleteInstanceInfoIfMine();
    if (instanceMutex) CloseHandle(instanceMutex);
    closesocket(server);
    WSACleanup();
    return 0;
}
