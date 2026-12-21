// EasyPlayer v2: native video (libmpv) + audio-only Chrome live caption.
// Video plays natively (no transcoding: HEVC/HDR/image subtitles work);
// only the audio is sent to a hidden Chrome window whose Live Caption /
// Live Translate bubble shows the translated captions. See GEMINI.md.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <tlhelp32.h>  // dedicated-Chrome process enumeration (v2.0.38)
#include <mmdeviceapi.h>  // default audio endpoint (v2.0.32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wincrypt.h>
#include <sddl.h>    // ConvertSidToStringSidW (UserChoice hash)
#include <bcrypt.h>  // MD5 for the UserChoice hash
#include <winhttp.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <initializer_list>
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
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")

// GDI+ lifetime for the Lucide icon renderer (v2.0.31). Constructed
// in wWinMain before the GUI/selftest paths; no GDI+ object outlives
// it (icons are drawn with stack objects only).
struct GdiPlusGuard {
    ULONG_PTR token = 0;
    GdiPlusGuard() {
        Gdiplus::GdiplusStartupInput input;
        if (Gdiplus::GdiplusStartup(&token, &input, nullptr) !=
            Gdiplus::Ok)
            token = 0;
    }
    ~GdiPlusGuard() {
        if (token) Gdiplus::GdiplusShutdown(token);
    }
};

static const wchar_t* kAppVersion = L"2.0.38";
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

// ---- dialog sizing (DPI + client area) ----
// BUG FIXED in v2.0.17: progress dialogs passed their intended CLIENT
// size (w,h) as the OUTER CreateWindow size and then placed controls
// (cancel button at h-56) as if the client area were w x h. The caption
// + borders eat ~39px (more at higher DPI), so the cancel button was
// clipped at the bottom even at 100% scaling. Dialogs must be created
// from a client size via AdjustWindowRectExForDpi, and every control
// coordinate/font must be scaled by dpi/96 (the manifest is
// PerMonitorV2, so Windows does not scale for us).
static int DpiForAnchor(HWND anchor) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static GetDpiForWindowFn fn = []() -> GetDpiForWindowFn {
        HMODULE u = GetModuleHandleW(L"user32.dll");
        return u ? (GetDpiForWindowFn)GetProcAddress(u, "GetDpiForWindow")
                 : nullptr;
    }();
    UINT dpi = 0;
    if (fn && anchor && IsWindow(anchor)) dpi = fn(anchor);
    if (!dpi) {
        HDC dc = GetDC(nullptr);
        if (dc) { dpi = (UINT)GetDeviceCaps(dc, LOGPIXELSX); ReleaseDC(nullptr, dc); }
    }
    return dpi ? (int)dpi : 96;
}
static int DpiScale(int v, int dpi) { return MulDiv(v, dpi, 96); }
// Outer size for a desired client size at dpi. Exposed for selftest.
static void DialogOuterSize(int clientW96, int clientH96, int dpi,
                            int& outerW, int& outerH,
                            DWORD extraStyle = 0) {
    RECT rc{0, 0, DpiScale(clientW96, dpi), DpiScale(clientH96, dpi)};
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | extraStyle;
    using AdjustFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    static AdjustFn fn = []() -> AdjustFn {
        HMODULE u = GetModuleHandleW(L"user32.dll");
        return u ? (AdjustFn)GetProcAddress(u, "AdjustWindowRectExForDpi")
                 : nullptr;
    }();
    if (fn) fn(&rc, style, FALSE, WS_EX_DLGMODALFRAME, (UINT)dpi);
    else AdjustWindowRectEx(&rc, style, FALSE, WS_EX_DLGMODALFRAME);
    outerW = rc.right - rc.left;
    outerH = rc.bottom - rc.top;
}
// ---------- design system (v2.0.29) ----------
// One spacing/radius/type scale for every window. 96-DPI units:
// margin 20, gap 8/12, control height 32-36, radius 8-10, body 14px,
// small 13px, semibold for primary labels/buttons. Dialogs use the
// light palette below on top of the themed (Common Controls v6)
// stock controls; the main bar/playlist use the skin palettes.
// Root cause of the old look: the manifest had no Common Controls
// v6 dependency, so every stock button/checkbox/combo/edit rendered
// in the Windows-classic style. Fixed in easyplayer.manifest.
static const COLORREF kDlgBg = RGB(247, 248, 250);
static const COLORREF kDlgText = RGB(27, 31, 36);
static const COLORREF kDlgMuted = RGB(95, 105, 117);
static const COLORREF kDlgAccent = RGB(0, 103, 192);
static const COLORREF kDlgSelBg = RGB(219, 234, 248);
static HBRUSH DialogBrush() {
    static HBRUSH b = CreateSolidBrush(kDlgBg);
    return b;
}
static HBRUSH DialogWhiteBrush() {
    static HBRUSH b = CreateSolidBrush(RGB(255, 255, 255));
    return b;
}
// WM_CTLCOLOR* for light dialogs: statics/checkboxes/group boxes sit
// on kDlgBg, editable surfaces stay white.
static LRESULT DialogCtlColor(UINT msg, WPARAM wp) {
    HDC dc = (HDC)wp;
    SetTextColor(dc, kDlgText);
    if (msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX) {
        SetBkColor(dc, RGB(255, 255, 255));
        return (LRESULT)DialogWhiteBrush();
    }
    SetBkMode(dc, TRANSPARENT);
    SetBkColor(dc, kDlgBg);
    return (LRESULT)DialogBrush();
}
#define EP_DLG_CTLCOLOR_CASES                                          \
    case WM_CTLCOLORSTATIC:                                            \
    case WM_CTLCOLORBTN:                                               \
    case WM_CTLCOLOREDIT:                                              \
    case WM_CTLCOLORLISTBOX:                                           \
        return DialogCtlColor(msg, wp);
// DWM window finish: rounded corners + caption/border colors that
// match the window body instead of the default gray frame (Win11;
// older Windows ignores unknown attributes).
static void ApplyDwmChrome(HWND hwnd, COLORREF caption, COLORREF text,
                           COLORREF border, bool dark) {
    if (!hwnd) return;
    using DwmSetFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    static DwmSetFn fn = []() -> DwmSetFn {
        HMODULE m = LoadLibraryW(L"dwmapi.dll");
        return m ? (DwmSetFn)GetProcAddress(m, "DwmSetWindowAttribute")
                 : nullptr;
    }();
    if (!fn) return;
    int corner = 2;  // DWMWCP_ROUND
    fn(hwnd, 33, &corner, sizeof(corner));
    int darkMode = dark ? 1 : 0;
    fn(hwnd, 20, &darkMode, sizeof(darkMode));  // immersive dark mode
    fn(hwnd, 34, &border, sizeof(border));      // border color
    fn(hwnd, 35, &caption, sizeof(caption));    // caption color
    fn(hwnd, 36, &text, sizeof(text));          // caption text color
}
// v2.0.32 (user: maximize/restore showed the video at a smaller
// size first, then snapping to fit): that intermediate frame is
// DWM's maximize/restore transition animation scaling a snapshot
// of the old window contents. Disabling transitions for the main
// window makes maximize/restore/minimize land directly at the
// final size, where Layout has already fitted the video exactly.
static bool g_dwmTransitionsDisabled = false;  // selftest evidence
static void DisableDwmTransitions(HWND hwnd) {
    if (!hwnd) return;
    using DwmSetFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    static DwmSetFn fn = []() -> DwmSetFn {
        HMODULE m = LoadLibraryW(L"dwmapi.dll");
        return m ? (DwmSetFn)GetProcAddress(m, "DwmSetWindowAttribute")
                 : nullptr;
    }();
    if (!fn) return;
    BOOL disable = TRUE;
    // DWMWA_TRANSITIONS_FORCEDISABLED = 3
    if (SUCCEEDED(fn(hwnd, 3, &disable, sizeof(disable))))
        g_dwmTransitionsDisabled = true;
}
static HFONT MakeUiFont(int dpi, int px, int weight) {
    return CreateFontW(-DpiScale(px, dpi), 0, 0, 0, weight, FALSE, FALSE,
                       FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH, L"Malgun Gothic");
}
static HFONT MakeDpiFont(int dpi) { return MakeUiFont(dpi, 14, FW_NORMAL); }
// Create a caption dialog whose CLIENT area is clientW96 x clientH96
// (96-DPI units), centered on anchor and clamped to its work area.
// Returns the window; *dpiOut receives the DPI used for control layout.
// extraStyle/unowned are for MODELESS windows (progress + settings,
// v2.0.18): unowned so the window does not stay glued above the main
// window, WS_MINIMIZEBOX so it can be put away without cancelling.
// anchor is then only used for centering/DPI, not as owner.
static HWND CreateClientDialog(const wchar_t* cls, const wchar_t* title,
                               int clientW96, int clientH96, HWND anchor,
                               HINSTANCE inst, int* dpiOut,
                               DWORD extraStyle = 0, bool unowned = false) {
    int dpi = DpiForAnchor(anchor);
    if (dpiOut) *dpiOut = dpi;
    int w = 0, h = 0;
    DialogOuterSize(clientW96, clientH96, dpi, w, h, extraStyle);
    int x = 100, y = 100;
    if (anchor && IsWindow(anchor)) {
        RECT mr;
        GetWindowRect(anchor, &mr);
        x = mr.left + ((mr.right - mr.left) - w) / 2;
        y = mr.top + ((mr.bottom - mr.top) - h) / 2;
        HMONITOR mon = MonitorFromWindow(anchor, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(mon, &mi)) {
            x = std::clamp(x, (int)mi.rcWork.left,
                           std::max((int)mi.rcWork.left,
                                    (int)mi.rcWork.right - w));
            y = std::clamp(y, (int)mi.rcWork.top,
                           std::max((int)mi.rcWork.top,
                                    (int)mi.rcWork.bottom - h));
        }
    }
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, cls, title,
                               WS_POPUP | WS_CAPTION | WS_SYSMENU |
                                   extraStyle,
                               x, y, w, h, unowned ? nullptr : anchor,
                               nullptr, inst, nullptr);
    ApplyDwmChrome(dlg, kDlgBg, kDlgText, RGB(205, 211, 219), false);
    return dlg;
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
enum { MPV_FORMAT_STRING = 1, MPV_FORMAT_FLAG = 3, MPV_FORMAT_DOUBLE = 5,
       MPV_FORMAT_NODE = 6, MPV_FORMAT_NODE_ARRAY = 7,
       MPV_FORMAT_NODE_MAP = 8, MPV_FORMAT_BYTE_ARRAY = 9 };
// mpv_node (client.h): audio-device-list is a node array of
// {name, description} maps (v2.0.32, measured on the shipped DLL).
struct mpv_node;
struct mpv_node_list {
    int num;
    mpv_node* values;
    char** keys;  // only for MPV_FORMAT_NODE_MAP
};
struct mpv_byte_array {
    void* data;
    size_t size;
};
struct mpv_node {
    union {
        char* string;
        int flag;
        long long int64;
        double double_;
        mpv_node_list* list;
        mpv_byte_array* ba;
    } u;
    int format;
};
typedef void (*PFN_mpv_free_node_contents)(mpv_node*);
typedef int (*PFN_mpv_command_node)(mpv_handle*, mpv_node*, mpv_node*);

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
    PFN_mpv_free_node_contents free_node_contents = nullptr;
    PFN_mpv_command_node command_node = nullptr;  // screenshot-raw (v2.0.33)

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
        free_node_contents =
            (PFN_mpv_free_node_contents)get("mpv_free_node_contents");
        command_node =
            (PFN_mpv_command_node)get("mpv_command_node");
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
    int SetPropRet(const char* name, const std::string& v) {
        return h ? set_prop(h, name, v.c_str()) : -1;
    }
    int CmdRet(std::vector<std::string> args) {
        if (!h) return -1;
        std::vector<const char*> a;
        for (auto& s : args) a.push_back(s.c_str());
        a.push_back(nullptr);
        return command(h, a.data());
    }
    void Cmd(std::vector<std::string> args) { CmdRet(args); }
    void Shutdown() {
        if (h) { destroy(h); h = nullptr; }
    }
};
static Mpv g_mpv;

// ---------- settings (persisted) ----------
// settings.ini is line-based key=value (UTF-8 values for paths/languages).
// Old v2.0.x files (same key names for the original seven settings) load
// unchanged; missing keys keep defaults.
struct ResumeEntry {
    std::wstring path;
    double pos = 0;
    double dur = 0;
};

// ---------- skin themes (stage 3) ----------
// Palette applied to the main window bar (buttons/status/time), the
// playlist window and the music label. The settings dialog keeps the
// standard Windows look and the video area stays black. No light
// purple (연보라) anywhere. g_set.theme stores the id below;
// g_themeIndex is what is currently shown (settings preview may
// differ from the saved theme until 확인).
struct ThemePalette {
    const char* id;
    const wchar_t* label;
    COLORREF barBg, barText;
    COLORREF btnBg, btnText, btnBorder;
    COLORREF accent, accentText;      // toggle-on / current item
    COLORREF toggleOffBg, toggleOffText;
    COLORREF listBg, listText, listSelBg, listSelText;
};
static const ThemePalette kThemes[] = {
    // v2.0.29: same 6 skins, refined values -- softer borders, less
    // saturated fills, accents kept readable (selftest contrast).
    {"dark", L"기본 다크",
     RGB(27, 30, 36), RGB(238, 241, 245),
     RGB(44, 49, 58), RGB(238, 241, 245), RGB(126, 136, 150),
     RGB(0, 110, 205), RGB(255, 255, 255),
     RGB(62, 68, 78), RGB(214, 220, 228),
     RGB(32, 36, 43), RGB(232, 236, 241), RGB(0, 110, 205), RGB(255, 255, 255)},
    {"light", L"라이트",
     RGB(243, 245, 248), RGB(27, 32, 40),
     RGB(255, 255, 255), RGB(27, 32, 40), RGB(120, 132, 148),
     RGB(0, 103, 192), RGB(255, 255, 255),
     RGB(222, 227, 234), RGB(52, 62, 76),
     RGB(255, 255, 255), RGB(27, 32, 40), RGB(0, 103, 192), RGB(255, 255, 255)},
    {"blue", L"블루",
     RGB(18, 40, 66), RGB(234, 243, 252),
     RGB(29, 62, 98), RGB(238, 246, 253), RGB(124, 168, 205),
     RGB(64, 169, 235), RGB(7, 30, 50),
     RGB(46, 76, 106), RGB(216, 233, 248),
     RGB(22, 47, 76), RGB(230, 240, 250), RGB(64, 169, 235), RGB(7, 30, 50)},
    {"green", L"그린",
     RGB(20, 45, 33), RGB(235, 247, 239),
     RGB(31, 68, 48), RGB(238, 249, 241), RGB(118, 175, 140),
     RGB(72, 188, 112), RGB(8, 38, 21),
     RGB(54, 80, 64), RGB(222, 240, 229),
     RGB(24, 54, 39), RGB(230, 245, 236), RGB(72, 188, 112), RGB(8, 38, 21)},
    {"orange", L"오렌지",
     RGB(54, 33, 19), RGB(255, 241, 229),
     RGB(86, 51, 28), RGB(255, 243, 231), RGB(208, 148, 98),
     RGB(242, 138, 42), RGB(50, 25, 4),
     RGB(98, 68, 48), RGB(248, 230, 212),
     RGB(62, 39, 23), RGB(250, 236, 224), RGB(242, 138, 42), RGB(50, 25, 4)},
    {"black", L"블랙",
     RGB(10, 10, 11), RGB(245, 245, 245),
     RGB(28, 28, 30), RGB(245, 245, 245), RGB(150, 150, 150),
     RGB(255, 200, 40), RGB(32, 25, 0),
     RGB(58, 58, 60), RGB(226, 226, 226),
     RGB(16, 16, 17), RGB(240, 240, 240), RGB(255, 200, 40), RGB(32, 25, 0)},
};
static const int kThemeCount = (int)(sizeof(kThemes) / sizeof(kThemes[0]));
static int g_themeIndex = 0;  // currently displayed (preview included)
static int ThemeIndexFromName(const std::string& name) {
    for (int i = 0; i < kThemeCount; i++)
        if (name == kThemes[i].id) return i;
    return 0;
}
static const ThemePalette& Theme() {
    return kThemes[std::clamp(g_themeIndex, 0, kThemeCount - 1)];
}
// WCAG contrast ratio, used by selftest to keep every theme readable.
static double ContrastRatio(COLORREF a, COLORREF b) {
    auto lum = [](COLORREF c) {
        auto chan = [](int v) {
            double x = v / 255.0;
            return x <= 0.03928 ? x / 12.92
                                : std::pow((x + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * chan(GetRValue(c)) + 0.7152 * chan(GetGValue(c)) +
               0.0722 * chan(GetBValue(c));
    };
    double la = lum(a), lb = lum(b);
    if (la < lb) std::swap(la, lb);
    return (la + 0.05) / (lb + 0.05);
}

// Blend two colors (t=0 -> a, t=1 -> b); used for the slider groove
// remainder so it stays visible on every skin, light included.
static COLORREF MixColor(COLORREF a, COLORREF b, double t) {
    auto mix = [t](int x, int y) { return (int)(x + (y - x) * t + 0.5); };
    return RGB(mix(GetRValue(a), GetRValue(b)),
               mix(GetGValue(a), GetGValue(b)),
               mix(GetBValue(a), GetBValue(b)));
}
static COLORREF SliderRestColor(const ThemePalette& t) {
    return MixColor(t.barBg, t.barText, 0.42);
}
// Main/playlist caption follows the skin (v2.0.29).
static void ApplyThemeChrome(HWND hwnd) {
    const ThemePalette& t = Theme();
    bool dark = ContrastRatio(t.barText, t.barBg) > 1 &&
                GetRValue(t.barBg) + GetGValue(t.barBg) +
                        GetBValue(t.barBg) <
                    384;
    ApplyDwmChrome(hwnd, t.barBg, t.barText,
                   MixColor(t.barBg, t.barText, 0.28), dark);
}
// Draw a seek/volume slider ourselves (v2.0.25, redesigned v2.0.27).
// Modern flat style: thin rounded groove (accent = elapsed, blended
// rest color), round thumb with an accent ring and barText fill,
// slightly larger on hover/focus. channel/thumb rects come from the
// trackbar so drawing lines up with click/drag positions.
// GHOST FIX (v2.0.27, user: "슬라이더는 이동하면 잔상이 남네"): our
// thumb is bigger than the stock trackbar thumb, and the stock
// control only invalidates its own thumb rects when the position
// changes -- so the part of our previous thumb outside that partial
// update region was never repainted and stayed as a ghost. This
// function always repaints the WHOLE client rect (background first),
// and SliderProc invalidates the whole control on every position
// change + double-buffers, so no previous thumb/fill can survive.
// Thumb-center travel range: the stock thumb center moves from
// channel.left+thumbW/2 to channel.right-thumbW/2. The groove is
// drawn over exactly this range and clicks map over exactly this
// range, so the drawn fill/thumb and the click position agree
// (v2.0.27, user: "슬라이더를 클릭하면 클릭한 그 위치로 이동해야
// 하는데 멋대로 이동하네" -- the stock trackbar only page-jumps on
// a channel click, and the old groove spanned the full channel
// rect while the thumb center never reached its ends).
static void SliderTravel(const RECT& rc, const RECT& channel,
                         const RECT& thumb, int dpi, int& travelL,
                         int& travelR) {
    int thumbW = thumb.right > thumb.left ? thumb.right - thumb.left
                                          : DpiScale(11, dpi);
    if (channel.right > channel.left) {
        travelL = channel.left + thumbW / 2;
        travelR = channel.right - thumbW / 2;
    } else {
        travelL = rc.left + DpiScale(10, dpi);
        travelR = rc.right - DpiScale(10, dpi);
    }
    if (travelR <= travelL) { travelL = rc.left + 4; travelR = rc.right - 4; }
}
static double SliderFracFromX(int x, int travelL, int travelR) {
    if (travelR <= travelL) return 0;
    return std::clamp((double)(x - travelL) / (travelR - travelL),
                      0.0, 1.0);
}
static void DrawSliderBar(HDC dc, const RECT& rc, const RECT& channel,
                          const RECT& thumb, double frac,
                          const ThemePalette& t, int dpi, bool seekBar,
                          bool focused, bool hover = false) {
    frac = std::clamp(frac, 0.0, 1.0);
    HBRUSH bg = CreateSolidBrush(t.barBg);
    FillRect(dc, &rc, bg);  // whole rect: erases any previous thumb
    DeleteObject(bg);
    int midY = (rc.top + rc.bottom) / 2;
    int grooveH = std::max(4, DpiScale(seekBar ? (hover ? 7 : 5)
                                               : (hover ? 6 : 5),
                                       dpi));
    int trackL = 0, trackR = 0;
    SliderTravel(rc, channel, thumb, dpi, trackL, trackR);
    RECT groove{trackL, midY - grooveH / 2, trackR,
                midY - grooveH / 2 + grooveH};
    int radius = grooveH;
    HBRUSH rest = CreateSolidBrush(SliderRestColor(t));
    HPEN oldPen = (HPEN)SelectObject(dc, GetStockObject(NULL_PEN));
    HBRUSH oldBrush = (HBRUSH)SelectObject(dc, rest);
    RoundRect(dc, groove.left, groove.top, groove.right, groove.bottom,
              radius, radius);
    int split = groove.left + (int)((groove.right - groove.left) * frac);
    if (split > groove.left) {
        HRGN clip = CreateRectRgn(groove.left, groove.top, split,
                                  groove.bottom);
        SelectClipRgn(dc, clip);
        HBRUSH acc = CreateSolidBrush(t.accent);
        SelectObject(dc, acc);
        RoundRect(dc, groove.left, groove.top, groove.right, groove.bottom,
                  radius, radius);
        SelectClipRgn(dc, nullptr);
        DeleteObject(clip);
        SelectObject(dc, rest);
        DeleteObject(acc);
    }
    int thumbD = std::max(12, DpiScale(seekBar ? (hover ? 18 : 15)
                                               : (hover ? 16 : 13),
                                       dpi));
    int cx = split;  // thumb center == fill split == click mapping
    cx = std::clamp(cx, (int)rc.left + thumbD / 2,
                    (int)rc.right - thumbD / 2);
    RECT tr{cx - thumbD / 2, midY - thumbD / 2, cx - thumbD / 2 + thumbD,
            midY - thumbD / 2 + thumbD};
    // Soft shadow, then barText fill with an accent ring.
    RECT sh = tr;
    OffsetRect(&sh, 0, std::max(1, DpiScale(1, dpi)));
    HBRUSH shadow = CreateSolidBrush(MixColor(t.barBg, RGB(0, 0, 0), 0.35));
    SelectObject(dc, shadow);
    SelectObject(dc, GetStockObject(NULL_PEN));
    Ellipse(dc, sh.left, sh.top, sh.right, sh.bottom);
    DeleteObject(shadow);
    HBRUSH fill = CreateSolidBrush(t.barText);
    HPEN ring = CreatePen(PS_SOLID,
                          std::max(2, DpiScale(focused ? 3 : 2, dpi)),
                          t.accent);
    SelectObject(dc, fill);
    SelectObject(dc, ring);
    Ellipse(dc, tr.left, tr.top, tr.right, tr.bottom);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(fill);
    DeleteObject(ring);
    DeleteObject(rest);
}
// Main-bar icons (v2.0.31): professionally designed open-source
// icon sets, used as-is from the official SVG files. The previous
// hand-drawn glyphs were rejected by the user ("니가 그린게 너무
// 구려 남이 그린거 찾아서 적용해", skip included: "스킵도
// 버려야지"); do not redraw or tweak these shapes locally. Every
// main-bar glyph, including rewind/fast-forward for skip, comes
// from the selected set, and the set can be switched independently
// of the color theme (설정 > 스킨·화면, 우클릭 > 스킨). Sets:
//   Lucide   ISC (Feather-derived glyphs MIT), commit 800d7ece
//   Tabler   MIT, commit 73028c74
//   Fluent   MIT (Microsoft), commit acc9fdaa, 24px regular
//   Phosphor MIT, regular weight
// Full notices ship as LICENSE-icons.txt and are summarized in
// 설정 > 정보. Rendering is GDI+ anti-aliased (stroke sets keep
// their 2-unit stroke on a 24 grid; fill sets fill their paths),
// so icons stay sharp at every DPI and take the skin foreground
// color for normal/hover/pressed/disabled/toggle states.
enum BarIcon {
    ICON_NONE = 0, ICON_OPEN, ICON_PLAY, ICON_PAUSE, ICON_BACK,
    ICON_FWD, ICON_SPEED, ICON_AUDIO, ICON_CC, ICON_TRANSLATE,
    ICON_PLAYLIST, ICON_SPEAKER, ICON_MUTED, ICON_UPDATE, ICON_FULL,
    ICON_SETTINGS
};
struct SvgIconElement {
    int type;           // 0 = path, 1 = rect, 2 = circle
    const char* path;   // SVG path data for type 0
    double x, y, w, h, rx, ry;
};
struct SvgIconGlyph {
    const char* name;
    const SvgIconElement* elements;
    int count;
};
static const SvgIconElement kLucide_folder_open[] = {
    {0, "m6 14 1.5-2.9A2 2 0 0 1 9.24 10H20a2 2 0 0 1 1.94 2.5l-1.54 6a2 2 0 0 1-1.95 1.5H4a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h3.9a2 2 0 0 1 1.69.9l.81 1.2a2 2 0 0 0 1.67.9H18a2 2 0 0 1 2 2v2", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_play[] = {
    {0, "M5 5a2 2 0 0 1 3.008-1.728l11.997 6.998a2 2 0 0 1 .003 3.458l-12 7A2 2 0 0 1 5 19z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_pause[] = {
    {1, nullptr, 14, 3, 5, 18, 1, 1},
    {1, nullptr, 5, 3, 5, 18, 1, 1},
};
static const SvgIconElement kLucide_rewind[] = {
    {0, "M12 6a2 2 0 0 0-3.414-1.414l-6 6a2 2 0 0 0 0 2.828l6 6A2 2 0 0 0 12 18z", 0, 0, 0, 0, 0, 0},
    {0, "M22 6a2 2 0 0 0-3.414-1.414l-6 6a2 2 0 0 0 0 2.828l6 6A2 2 0 0 0 22 18z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_fast_forward[] = {
    {0, "M12 6a2 2 0 0 1 3.414-1.414l6 6a2 2 0 0 1 0 2.828l-6 6A2 2 0 0 1 12 18z", 0, 0, 0, 0, 0, 0},
    {0, "M2 6a2 2 0 0 1 3.414-1.414l6 6a2 2 0 0 1 0 2.828l-6 6A2 2 0 0 1 2 18z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_gauge[] = {
    {0, "m12 14 4-4", 0, 0, 0, 0, 0, 0},
    {0, "M3.34 19a10 10 0 1 1 17.32 0", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_audio_lines[] = {
    {0, "M2 10v3", 0, 0, 0, 0, 0, 0},
    {0, "M6 6v11", 0, 0, 0, 0, 0, 0},
    {0, "M10 3v18", 0, 0, 0, 0, 0, 0},
    {0, "M14 8v7", 0, 0, 0, 0, 0, 0},
    {0, "M18 5v13", 0, 0, 0, 0, 0, 0},
    {0, "M22 10v3", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_captions[] = {
    {1, nullptr, 3, 5, 18, 14, 2, 2},
    {0, "M7 15h4m4 0h2M7 11h2m4 0h4", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_languages[] = {
    {0, "m5 8 6 6", 0, 0, 0, 0, 0, 0},
    {0, "m4 14 6-6 2-3", 0, 0, 0, 0, 0, 0},
    {0, "M2 5h12", 0, 0, 0, 0, 0, 0},
    {0, "M7 2h1", 0, 0, 0, 0, 0, 0},
    {0, "m22 22-5-10-5 10", 0, 0, 0, 0, 0, 0},
    {0, "M14 18h6", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_list_video[] = {
    {0, "M21 5H3", 0, 0, 0, 0, 0, 0},
    {0, "M10 12H3", 0, 0, 0, 0, 0, 0},
    {0, "M10 19H3", 0, 0, 0, 0, 0, 0},
    {0, "M15 12.003a1 1 0 0 1 1.517-.859l4.997 2.997a1 1 0 0 1 0 1.718l-4.997 2.997a1 1 0 0 1-1.517-.86z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_volume_2[] = {
    {0, "M11 4.702a.705.705 0 0 0-1.203-.498L6.413 7.587A1.4 1.4 0 0 1 5.416 8H3a1 1 0 0 0-1 1v6a1 1 0 0 0 1 1h2.416a1.4 1.4 0 0 1 .997.413l3.383 3.384A.705.705 0 0 0 11 19.298z", 0, 0, 0, 0, 0, 0},
    {0, "M16 9a5 5 0 0 1 0 6", 0, 0, 0, 0, 0, 0},
    {0, "M19.364 18.364a9 9 0 0 0 0-12.728", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_volume_x[] = {
    {0, "M11 4.702a.7.7 0 0 0-1.203-.498L6.413 7.587A1.4 1.4 0 0 1 5.416 8H3a1 1 0 0 0-1 1v6a1 1 0 0 0 1 1h2.416a1.4 1.4 0 0 1 .997.413l3.383 3.384A.7.7 0 0 0 11 19.298z", 0, 0, 0, 0, 0, 0},
    {0, "m16.5 14.5 5-5", 0, 0, 0, 0, 0, 0},
    {0, "m16.5 9.5 5 5", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_download[] = {
    {0, "M12 15V3", 0, 0, 0, 0, 0, 0},
    {0, "M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4", 0, 0, 0, 0, 0, 0},
    {0, "m7 10 5 5 5-5", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_maximize[] = {
    {0, "M8 3H5a2 2 0 0 0-2 2v3", 0, 0, 0, 0, 0, 0},
    {0, "M21 8V5a2 2 0 0 0-2-2h-3", 0, 0, 0, 0, 0, 0},
    {0, "M3 16v3a2 2 0 0 0 2 2h3", 0, 0, 0, 0, 0, 0},
    {0, "M16 21h3a2 2 0 0 0 2-2v-3", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kLucide_settings[] = {
    {0, "M9.671 4.136a2.34 2.34 0 0 1 4.659 0 2.34 2.34 0 0 0 3.319 1.915 2.34 2.34 0 0 1 2.33 4.033 2.34 2.34 0 0 0 0 3.831 2.34 2.34 0 0 1-2.33 4.033 2.34 2.34 0 0 0-3.319 1.915 2.34 2.34 0 0 1-4.659 0 2.34 2.34 0 0 0-3.32-1.915 2.34 2.34 0 0 1-2.33-4.033 2.34 2.34 0 0 0 0-3.831A2.34 2.34 0 0 1 6.35 6.051a2.34 2.34 0 0 0 3.319-1.915", 0, 0, 0, 0, 0, 0},
    {2, nullptr, 12, 12, 3, 0, 0, 0},
};
static const SvgIconGlyph kIconsLucide[] = {
    {"folder-open", kLucide_folder_open, (int)(sizeof(kLucide_folder_open) / sizeof(kLucide_folder_open[0]))},
    {"play", kLucide_play, (int)(sizeof(kLucide_play) / sizeof(kLucide_play[0]))},
    {"pause", kLucide_pause, (int)(sizeof(kLucide_pause) / sizeof(kLucide_pause[0]))},
    {"rewind", kLucide_rewind, (int)(sizeof(kLucide_rewind) / sizeof(kLucide_rewind[0]))},
    {"fast-forward", kLucide_fast_forward, (int)(sizeof(kLucide_fast_forward) / sizeof(kLucide_fast_forward[0]))},
    {"gauge", kLucide_gauge, (int)(sizeof(kLucide_gauge) / sizeof(kLucide_gauge[0]))},
    {"audio-lines", kLucide_audio_lines, (int)(sizeof(kLucide_audio_lines) / sizeof(kLucide_audio_lines[0]))},
    {"captions", kLucide_captions, (int)(sizeof(kLucide_captions) / sizeof(kLucide_captions[0]))},
    {"languages", kLucide_languages, (int)(sizeof(kLucide_languages) / sizeof(kLucide_languages[0]))},
    {"list-video", kLucide_list_video, (int)(sizeof(kLucide_list_video) / sizeof(kLucide_list_video[0]))},
    {"volume-2", kLucide_volume_2, (int)(sizeof(kLucide_volume_2) / sizeof(kLucide_volume_2[0]))},
    {"volume-x", kLucide_volume_x, (int)(sizeof(kLucide_volume_x) / sizeof(kLucide_volume_x[0]))},
    {"download", kLucide_download, (int)(sizeof(kLucide_download) / sizeof(kLucide_download[0]))},
    {"maximize", kLucide_maximize, (int)(sizeof(kLucide_maximize) / sizeof(kLucide_maximize[0]))},
    {"settings", kLucide_settings, (int)(sizeof(kLucide_settings) / sizeof(kLucide_settings[0]))},
};
static const SvgIconElement kTabler_folder_open[] = {
    {0, "M5 19l2.757 -7.351a1 1 0 0 1 .936 -.649h12.307a1 1 0 0 1 .986 1.164l-.996 5.211a2 2 0 0 1 -1.964 1.625h-14.026a2 2 0 0 1 -2 -2v-11a2 2 0 0 1 2 -2h4l3 3h7a2 2 0 0 1 2 2v2", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_player_play[] = {
    {0, "M7 4v16l13 -8l-13 -8", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_player_pause[] = {
    {0, "M6 6a1 1 0 0 1 1 -1h2a1 1 0 0 1 1 1v12a1 1 0 0 1 -1 1h-2a1 1 0 0 1 -1 -1l0 -12", 0, 0, 0, 0, 0, 0},
    {0, "M14 6a1 1 0 0 1 1 -1h2a1 1 0 0 1 1 1v12a1 1 0 0 1 -1 1h-2a1 1 0 0 1 -1 -1l0 -12", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_player_skip_back[] = {
    {0, "M20 5v14l-12 -7l12 -7", 0, 0, 0, 0, 0, 0},
    {0, "M4 5l0 14", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_player_skip_forward[] = {
    {0, "M4 5v14l12 -7l-12 -7", 0, 0, 0, 0, 0, 0},
    {0, "M20 5l0 14", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_gauge[] = {
    {0, "M3 12a9 9 0 1 0 18 0a9 9 0 1 0 -18 0", 0, 0, 0, 0, 0, 0},
    {0, "M11 12a1 1 0 1 0 2 0a1 1 0 1 0 -2 0", 0, 0, 0, 0, 0, 0},
    {0, "M13.41 10.59l2.59 -2.59", 0, 0, 0, 0, 0, 0},
    {0, "M7 12a5 5 0 0 1 5 -5", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_waveform[] = {
    {0, "M4 10.5v3", 0, 0, 0, 0, 0, 0},
    {0, "M8 7v10", 0, 0, 0, 0, 0, 0},
    {0, "M12 8v8", 0, 0, 0, 0, 0, 0},
    {0, "M16 4v16", 0, 0, 0, 0, 0, 0},
    {0, "M20 10v4", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_subtitles[] = {
    {0, "M18 5a3 3 0 0 1 3 3v8a3 3 0 0 1 -3 3h-12a3 3 0 0 1 -3 -3v-8a3 3 0 0 1 3 -3l12 0", 0, 0, 0, 0, 0, 0},
    {0, "M7 15h5", 0, 0, 0, 0, 0, 0},
    {0, "M15 15h2", 0, 0, 0, 0, 0, 0},
    {0, "M17 12h-3", 0, 0, 0, 0, 0, 0},
    {0, "M11 12h-1", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_language[] = {
    {0, "M9 6.371c0 4.418 -2.239 6.629 -5 6.629", 0, 0, 0, 0, 0, 0},
    {0, "M4 6.371h7", 0, 0, 0, 0, 0, 0},
    {0, "M5 9c0 2.144 2.252 3.908 6 4", 0, 0, 0, 0, 0, 0},
    {0, "M12 20l4 -9l4 9", 0, 0, 0, 0, 0, 0},
    {0, "M19.1 18h-6.2", 0, 0, 0, 0, 0, 0},
    {0, "M6.694 3l.793 .582", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_playlist[] = {
    {0, "M11 17a3 3 0 1 0 6 0a3 3 0 1 0 -6 0", 0, 0, 0, 0, 0, 0},
    {0, "M17 17v-13h4", 0, 0, 0, 0, 0, 0},
    {0, "M13 5h-10", 0, 0, 0, 0, 0, 0},
    {0, "M3 9l10 0", 0, 0, 0, 0, 0, 0},
    {0, "M9 13h-6", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_volume[] = {
    {0, "M15 8a5 5 0 0 1 0 8", 0, 0, 0, 0, 0, 0},
    {0, "M17.7 5a9 9 0 0 1 0 14", 0, 0, 0, 0, 0, 0},
    {0, "M6 15h-2a1 1 0 0 1 -1 -1v-4a1 1 0 0 1 1 -1h2l3.5 -4.5a.8 .8 0 0 1 1.5 .5v14a.8 .8 0 0 1 -1.5 .5l-3.5 -4.5", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_volume_off[] = {
    {0, "M15 8a5 5 0 0 1 1.912 4.934m-1.377 2.602a5 5 0 0 1 -.535 .464", 0, 0, 0, 0, 0, 0},
    {0, "M17.7 5a9 9 0 0 1 2.362 11.086m-1.676 2.299a9 9 0 0 1 -.686 .615", 0, 0, 0, 0, 0, 0},
    {0, "M9.069 5.054l.431 -.554a.8 .8 0 0 1 1.5 .5v2m0 4v8a.8 .8 0 0 1 -1.5 .5l-3.5 -4.5h-2a1 1 0 0 1 -1 -1v-4a1 1 0 0 1 1 -1h2l1.294 -1.664", 0, 0, 0, 0, 0, 0},
    {0, "M3 3l18 18", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_download[] = {
    {0, "M4 17v2a2 2 0 0 0 2 2h12a2 2 0 0 0 2 -2v-2", 0, 0, 0, 0, 0, 0},
    {0, "M7 11l5 5l5 -5", 0, 0, 0, 0, 0, 0},
    {0, "M12 4l0 12", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_maximize[] = {
    {0, "M4 8v-2a2 2 0 0 1 2 -2h2", 0, 0, 0, 0, 0, 0},
    {0, "M4 16v2a2 2 0 0 0 2 2h2", 0, 0, 0, 0, 0, 0},
    {0, "M16 4h2a2 2 0 0 1 2 2v2", 0, 0, 0, 0, 0, 0},
    {0, "M16 20h2a2 2 0 0 0 2 -2v-2", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kTabler_settings[] = {
    {0, "M10.325 4.317c.426 -1.756 2.924 -1.756 3.35 0a1.724 1.724 0 0 0 2.573 1.066c1.543 -.94 3.31 .826 2.37 2.37a1.724 1.724 0 0 0 1.065 2.572c1.756 .426 1.756 2.924 0 3.35a1.724 1.724 0 0 0 -1.066 2.573c.94 1.543 -.826 3.31 -2.37 2.37a1.724 1.724 0 0 0 -2.572 1.065c-.426 1.756 -2.924 1.756 -3.35 0a1.724 1.724 0 0 0 -2.573 -1.066c-1.543 .94 -3.31 -.826 -2.37 -2.37a1.724 1.724 0 0 0 -1.065 -2.572c-1.756 -.426 -1.756 -2.924 0 -3.35a1.724 1.724 0 0 0 1.066 -2.573c-.94 -1.543 .826 -3.31 2.37 -2.37c1 .608 2.296 .07 2.572 -1.065", 0, 0, 0, 0, 0, 0},
    {0, "M9 12a3 3 0 1 0 6 0a3 3 0 0 0 -6 0", 0, 0, 0, 0, 0, 0},
};
static const SvgIconGlyph kIconsTabler[] = {
    {"folder-open", kTabler_folder_open, (int)(sizeof(kTabler_folder_open) / sizeof(kTabler_folder_open[0]))},
    {"player-play", kTabler_player_play, (int)(sizeof(kTabler_player_play) / sizeof(kTabler_player_play[0]))},
    {"player-pause", kTabler_player_pause, (int)(sizeof(kTabler_player_pause) / sizeof(kTabler_player_pause[0]))},
    {"player-skip-back", kTabler_player_skip_back, (int)(sizeof(kTabler_player_skip_back) / sizeof(kTabler_player_skip_back[0]))},
    {"player-skip-forward", kTabler_player_skip_forward, (int)(sizeof(kTabler_player_skip_forward) / sizeof(kTabler_player_skip_forward[0]))},
    {"gauge", kTabler_gauge, (int)(sizeof(kTabler_gauge) / sizeof(kTabler_gauge[0]))},
    {"waveform", kTabler_waveform, (int)(sizeof(kTabler_waveform) / sizeof(kTabler_waveform[0]))},
    {"subtitles", kTabler_subtitles, (int)(sizeof(kTabler_subtitles) / sizeof(kTabler_subtitles[0]))},
    {"language", kTabler_language, (int)(sizeof(kTabler_language) / sizeof(kTabler_language[0]))},
    {"playlist", kTabler_playlist, (int)(sizeof(kTabler_playlist) / sizeof(kTabler_playlist[0]))},
    {"volume", kTabler_volume, (int)(sizeof(kTabler_volume) / sizeof(kTabler_volume[0]))},
    {"volume-off", kTabler_volume_off, (int)(sizeof(kTabler_volume_off) / sizeof(kTabler_volume_off[0]))},
    {"download", kTabler_download, (int)(sizeof(kTabler_download) / sizeof(kTabler_download[0]))},
    {"maximize", kTabler_maximize, (int)(sizeof(kTabler_maximize) / sizeof(kTabler_maximize[0]))},
    {"settings", kTabler_settings, (int)(sizeof(kTabler_settings) / sizeof(kTabler_settings[0]))},
};
static const SvgIconElement kFluent_folder_open[] = {
    {0, "M3.50014 6.25C3.50014 5.2835 4.28364 4.5 5.25014 4.5H8.12882C8.32773 4.5 8.5185 4.57902 8.65915 4.71967L10.7198 6.78033C10.8605 6.92098 11.0512 7 11.2501 7H16.7501C17.7166 7 18.5001 7.7835 18.5001 8.75C18.5001 8.83602 18.5146 8.91866 18.5413 8.99561L8.71867 8.99561C7.37893 8.99561 6.14095 9.71035 5.47108 10.8706L3.50014 14.2844V6.25ZM2.00036 17.7883C2.02089 19.5656 3.468 21 5.25014 21H11.0001C11.0292 21 11.058 20.9983 11.0862 20.9951H16.2812C17.6209 20.9951 18.8589 20.2804 19.5288 19.1201L22.5596 13.8706C23.7748 11.7657 22.3337 9.14964 19.9567 9.00214C19.9848 8.92334 20.0001 8.83846 20.0001 8.75C20.0001 6.95507 18.5451 5.5 16.7501 5.5H11.5608L9.71981 3.65901C9.29786 3.23705 8.72556 3 8.12882 3H5.25014C3.45522 3 2.00014 4.45507 2.00014 6.25V17.71C1.9999 17.7362 1.99997 17.7623 2.00036 17.7883ZM8.71867 10.4956L19.745 10.4956C21.0921 10.4956 21.9341 11.9539 21.2605 13.1206L18.2297 18.3701C17.8278 19.0663 17.085 19.4951 16.2812 19.4951H5.25485C3.9077 19.4951 3.06573 18.0368 3.7393 16.8701L6.77011 11.6206C7.17204 10.9245 7.91482 10.4956 8.71867 10.4956Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_play[] = {
    {0, "M7.60846 4.61489C7.1087 4.34296 6.5 4.70472 6.5 5.27368V18.726C6.5 19.2949 7.1087 19.6567 7.60846 19.3848L19.97 12.6586C20.4921 12.3746 20.4921 11.6251 19.97 11.341L7.60846 4.61489ZM5 5.27368C5 3.56682 6.82609 2.48151 8.32538 3.2973L20.687 10.0235C22.2531 10.8756 22.2531 13.124 20.687 13.9762L8.32538 20.7024C6.82609 21.5181 5 20.4328 5 18.726V5.27368Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_pause[] = {
    {0, "M6.25 3C5.00736 3 4 4.00736 4 5.25V18.75C4 19.9926 5.00736 21 6.25 21H8.75C9.99264 21 11 19.9926 11 18.75V5.25C11 4.00736 9.99264 3 8.75 3H6.25ZM5.5 5.25C5.5 4.83579 5.83579 4.5 6.25 4.5H8.75C9.16421 4.5 9.5 4.83579 9.5 5.25V18.75C9.5 19.1642 9.16421 19.5 8.75 19.5H6.25C5.83579 19.5 5.5 19.1642 5.5 18.75V5.25ZM15.25 3C14.0074 3 13 4.00736 13 5.25V18.75C13 19.9926 14.0074 21 15.25 21H17.75C18.9926 21 20 19.9926 20 18.75V5.25C20 4.00736 18.9926 3 17.75 3H15.25ZM14.5 5.25C14.5 4.83579 14.8358 4.5 15.25 4.5H17.75C18.1642 4.5 18.5 4.83579 18.5 5.25V18.75C18.5 19.1642 18.1642 19.5 17.75 19.5H15.25C14.8358 19.5 14.5 19.1642 14.5 18.75V5.25Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_rewind[] = {
    {0, "M12.5007 5.50289C12.5007 4.22384 11.0026 3.5316 10.0285 4.36058L2.61872 10.6668C1.79765 11.3656 1.79767 12.6334 2.61875 13.3322L10.0285 19.6381C11.0026 20.4671 12.5007 19.7748 12.5007 18.4958V14.5081L18.5295 19.6387C19.5035 20.4677 21.0016 19.7754 21.0016 18.4964V5.50352C21.0016 4.22446 19.5035 3.53223 18.5295 4.36121L12.5007 9.49209V5.50289ZM12.5007 12.5384V11.4618L19.5016 5.50352V18.4964L12.5007 12.5384ZM3.5909 11.8091L11.0007 5.50289V18.4958L3.5909 12.1899C3.47361 12.0901 3.4736 11.9089 3.5909 11.8091Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_fast_forward[] = {
    {0, "M11.5 5.50289C11.5 4.22384 12.9981 3.5316 13.9722 4.36058L21.3819 10.6668C22.203 11.3656 22.203 12.6334 21.3819 13.3322L13.9721 19.6381C12.9981 20.4671 11.5 19.7748 11.5 18.4958V14.5091L5.47215 19.639C4.4981 20.4679 3 19.7757 3 18.4966V5.50373C3 4.22468 4.49813 3.53244 5.47218 4.36142L11.5 9.49148V5.50289ZM11.5 11.4612L4.5 5.50373V18.4966L11.5 12.5395V11.4612ZM20.4098 11.8091L13 5.50289V18.4958L20.4098 12.1899C20.5271 12.0901 20.5271 11.9089 20.4098 11.8091Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_gauge[] = {
    {0, "M7.93413 16.0659C8.22703 16.3588 8.22703 16.8336 7.93413 17.1265C7.64124 17.4194 7.16637 17.4194 6.87347 17.1265C4.04217 14.2952 4.04217 9.70478 6.87347 6.87348C8.71833 5.02862 11.3099 4.38674 13.6723 4.94459C14.0755 5.03978 14.3251 5.44375 14.2299 5.84687C14.1347 6.25 13.7308 6.49963 13.3276 6.40444C11.45 5.96106 9.39622 6.47205 7.93413 7.93414C5.68862 10.1797 5.68862 13.8203 7.93413 16.0659ZM17.8879 9.1415C18.2789 9.00477 18.7067 9.21089 18.8435 9.60189C19.7333 12.1463 19.1624 15.0907 17.1265 17.1265C16.8336 17.4194 16.3588 17.4194 16.0659 17.1265C15.773 16.8336 15.773 16.3588 16.0659 16.0659C17.6791 14.4526 18.1344 12.1183 17.4276 10.097C17.2908 9.70604 17.4969 9.27824 17.8879 9.1415ZM15.8791 6.66732C16.1062 6.47297 16.439 6.46653 16.6734 6.65195C16.9078 6.83738 16.9781 7.16278 16.8412 7.42842L16.7119 7.67862C16.6295 7.83801 16.5113 8.06624 16.3681 8.34179C16.0818 8.89278 15.6954 9.63339 15.2955 10.3912C14.8959 11.1485 14.4815 11.9253 14.1395 12.5479C13.9686 12.8589 13.8142 13.1344 13.6879 13.3509C13.5703 13.5524 13.4548 13.7421 13.3688 13.8508C12.7263 14.6629 11.5471 14.8004 10.735 14.1579C9.92288 13.5154 9.78538 12.3362 10.4279 11.5241C10.5139 11.4154 10.672 11.2593 10.8409 11.0986C11.0226 10.9258 11.2552 10.7121 11.5185 10.4744C12.0457 9.9983 12.7063 9.41631 13.3514 8.85315C13.9969 8.28961 14.6288 7.74321 15.0991 7.33783C15.3343 7.1351 15.5292 6.96755 15.6654 6.85065L15.8791 6.66732ZM22 12C22 17.5228 17.5228 22 12 22C6.47715 22 2 17.5228 2 12C2 6.47715 6.47715 2 12 2C17.5228 2 22 6.47715 22 12ZM3.5 12C3.5 16.6944 7.30558 20.5 12 20.5C16.6944 20.5 20.5 16.6944 20.5 12C20.5 7.30558 16.6944 3.5 12 3.5C7.30558 3.5 3.5 7.30558 3.5 12Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_music_note_2[] = {
    {0, "M19.6977 2.14829C19.8879 2.28981 20 2.51293 20 2.75001V16.25C20 16.2767 19.9986 16.303 19.9959 16.329C19.9986 16.3856 20 16.4427 20 16.5C20 18.433 18.433 20 16.5 20C14.567 20 13 18.433 13 16.5C13 14.567 14.567 13 16.5 13C17.2436 13 17.9331 13.2319 18.5 13.6273V7.75803L10 10.308V18.25C10 18.2766 9.99861 18.303 9.99589 18.3289C9.99862 18.3856 10 18.4426 10 18.5C10 20.433 8.433 22 6.5 22C4.567 22 3 20.433 3 18.5C3 16.567 4.567 15 6.5 15C7.24362 15 7.93308 15.2319 8.5 15.6273V5.75001C8.5 5.4188 8.71725 5.12681 9.03449 5.03164L19.0345 2.03164C19.2616 1.96351 19.5075 2.00677 19.6977 2.14829ZM10 8.74198L18.5 6.19198V3.75803L10 6.30803V8.74198ZM6.5 16.5C5.39543 16.5 4.5 17.3954 4.5 18.5C4.5 19.6046 5.39543 20.5 6.5 20.5C7.60457 20.5 8.5 19.6046 8.5 18.5C8.5 17.3954 7.60457 16.5 6.5 16.5ZM14.5 16.5C14.5 17.6046 15.3954 18.5 16.5 18.5C17.6046 18.5 18.5 17.6046 18.5 16.5C18.5 15.3954 17.6046 14.5 16.5 14.5C15.3954 14.5 14.5 15.3954 14.5 16.5Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_closed_caption[] = {
    {0, "M18.75 4C20.5449 4 22 5.45507 22 7.25V16.7546C22 18.5495 20.5449 20.0046 18.75 20.0046H5.25C3.45507 20.0046 2 18.5495 2 16.7546V7.25C2 5.51697 3.35645 4.10075 5.06558 4.00514L5.25 4H18.75ZM18.75 5.5H5.25L5.10647 5.5058C4.20711 5.57881 3.5 6.33183 3.5 7.25V16.7546C3.5 17.7211 4.2835 18.5046 5.25 18.5046H18.75C19.7165 18.5046 20.5 17.7211 20.5 16.7546V7.25C20.5 6.2835 19.7165 5.5 18.75 5.5ZM5.5 12C5.5 8.85442 8.21322 7.22469 10.6216 8.59854C10.9814 8.80378 11.1067 9.26183 10.9015 9.62162C10.6962 9.98141 10.2382 10.1067 9.87838 9.90146C8.48071 9.10417 7 9.99357 7 12C7 14.0046 8.48411 14.8962 9.8792 14.1027C10.2392 13.8979 10.6971 14.0238 10.9019 14.3838C11.1067 14.7439 10.9808 15.2018 10.6208 15.4066C8.21539 16.7747 5.5 15.1433 5.5 12ZM13 12C13 8.85442 15.7132 7.22469 18.1216 8.59854C18.4814 8.80378 18.6067 9.26183 18.4015 9.62162C18.1962 9.98141 17.7382 10.1067 17.3784 9.90146C15.9807 9.10417 14.5 9.99357 14.5 12C14.5 14.0046 15.9841 14.8962 17.3792 14.1027C17.7392 13.8979 18.1971 14.0238 18.4019 14.3838C18.6067 14.7439 18.4808 15.2018 18.1208 15.4066C15.7154 16.7747 13 15.1433 13 12Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_translate[] = {
    {0, "M3.38512 5.99684C3.95773 5.68087 5.72117 4.87812 7.96084 5.52973L7.96246 5.5302C9.19434 5.89161 9.86774 6.64077 10.1986 7.46992C10.4993 8.22357 10.4988 9.00607 10.4985 9.46019L10.4985 15.2499C10.4985 15.6641 10.1627 15.9999 9.7485 15.9999C9.33429 15.9999 8.9985 15.6641 8.9985 15.2499V14.9493C8.87408 15.0233 8.74209 15.098 8.60343 15.1716C7.65146 15.6771 6.2756 16.1903 4.84609 15.933C3.26232 15.648 2.27037 14.3381 2.04591 12.9814C1.81748 11.6007 2.36169 10.0442 3.94794 9.2844C5.38792 8.59465 6.93793 8.656 8.07049 8.85729C8.41199 8.91798 8.72336 8.99277 8.99259 9.06798C8.97952 8.71671 8.93783 8.35777 8.80538 8.02581C8.63905 7.60895 8.31403 7.19678 7.54098 6.96977C5.84606 6.47698 4.51469 7.08675 4.10982 7.31016C3.74715 7.51028 3.29093 7.37851 3.09081 7.01585C2.89069 6.65319 3.02245 6.19696 3.38512 5.99684ZM7.80802 10.3341C6.82165 10.1588 5.63338 10.1403 4.59594 10.6372C3.70477 11.0641 3.3884 11.9061 3.52579 12.7366C3.66714 13.5909 4.26739 14.3048 5.11177 14.4567C6.0502 14.6256 7.05912 14.2933 7.89995 13.8468C8.3091 13.6295 8.6526 13.399 8.89337 13.2228C8.93112 13.1952 8.96621 13.169 8.9985 13.1445V10.6384C8.70564 10.54 8.29139 10.4201 7.80802 10.3341ZM16.4851 7.03816C16.8782 7.16867 17.0911 7.59315 16.9606 7.98627C16.8712 8.25548 16.7758 8.59615 16.6897 8.92595C17.638 8.83768 18.5598 8.70023 19.3278 8.5198C19.731 8.42507 20.1347 8.67517 20.2294 9.0784C20.3242 9.48164 20.0741 9.88532 19.6708 9.98005C18.6981 10.2085 17.519 10.3717 16.3347 10.4611C16.2253 11.0074 16.1409 11.5056 16.0776 11.9612C16.6648 11.7941 17.2249 11.7192 17.7498 11.7233C17.7638 11.3214 18.0941 10.9999 18.4994 10.9999C18.9136 10.9999 19.2494 11.3357 19.2494 11.7499C19.2494 11.8244 19.2485 11.8983 19.2466 11.9718C20.4505 12.3851 21.3377 13.2795 21.7509 14.3954C22.1153 15.3793 22.091 16.5028 21.5972 17.5227C21.101 18.5477 20.1568 19.4168 18.7703 19.95C18.3837 20.0986 17.9497 19.9057 17.8011 19.5191C17.6524 19.1325 17.8453 18.6986 18.2319 18.5499C19.3147 18.1336 19.9396 17.5044 20.2472 16.8691C20.5572 16.2287 20.5716 15.53 20.3443 14.9164C20.1355 14.3526 19.704 13.8292 19.0663 13.5171C18.6958 15.2554 17.8044 16.6281 16.7811 17.5638C16.8378 17.6964 16.8948 17.8361 16.9514 17.9877C17.0963 18.3758 16.8991 18.8078 16.511 18.9526C16.123 19.0975 15.691 18.9003 15.5461 18.5122C15.5404 18.4969 15.5345 18.4814 15.5284 18.4658C15.1137 18.6917 14.6937 18.8529 14.2882 18.94C13.5672 19.0948 12.7306 19.0388 12.1588 18.4545C11.293 17.5681 11.3404 16.1773 11.9536 15.0116C12.431 14.1039 13.2772 13.2417 14.4921 12.5993C14.5511 11.9846 14.6486 11.3011 14.7923 10.5354C14.1383 10.5486 13.5112 10.5367 12.9481 10.4982C12.5349 10.4699 12.2228 10.112 12.251 9.69875C12.2793 9.2855 12.6372 8.97341 13.0505 9.00167C13.6717 9.04416 14.3812 9.05131 15.1174 9.02611C15.233 8.55361 15.3891 7.95914 15.537 7.51365C15.6675 7.12053 16.092 6.90765 16.4851 7.03816ZM14.427 14.4102C13.881 14.8235 13.5074 15.2797 13.2811 15.7099C12.8375 16.5533 12.9922 17.1609 13.231 17.4054C13.2861 17.4617 13.4885 17.5775 13.9734 17.4734C14.3185 17.3993 14.6448 17.2708 14.95 17.0996C14.7998 16.7011 14.6582 16.2459 14.5639 15.7273C14.4926 15.3354 14.4442 14.9012 14.427 14.4102ZM16.1816 16.0705C16.8948 15.2445 17.3862 14.1891 17.5952 13.2224C17.1917 13.235 16.7484 13.313 16.2668 13.4719C16.1504 13.5104 16.0374 13.5507 15.9279 13.5928C15.8999 14.367 15.9506 14.9693 16.0397 15.4589C16.081 15.686 16.1288 15.8869 16.1816 16.0705Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_text_bullet_list_ltr[] = {
    {0, "M3.24929 17.5C3.93925 17.5 4.49858 18.0593 4.49858 18.7493C4.49858 19.4393 3.93925 19.9986 3.24929 19.9986C2.55933 19.9986 2 19.4393 2 18.7493C2 18.0593 2.55933 17.5 3.24929 17.5ZM6.75 18H21.25C21.6642 18 22 18.3358 22 18.75C22 19.1297 21.7178 19.4435 21.3518 19.4932L21.25 19.5H6.75C6.33579 19.5 6 19.1642 6 18.75C6 18.3703 6.28215 18.0565 6.64823 18.0068L6.75 18H21.25H6.75ZM3.24929 11C3.93925 11 4.49858 11.5593 4.49858 12.2493C4.49858 12.9393 3.93925 13.4986 3.24929 13.4986C2.55933 13.4986 2 12.9393 2 12.2493C2 11.5593 2.55933 11 3.24929 11ZM6.75 11.5H21.25C21.6642 11.5 22 11.8358 22 12.25C22 12.6297 21.7178 12.9435 21.3518 12.9932L21.25 13H6.75C6.33579 13 6 12.6642 6 12.25C6 11.8703 6.28215 11.5565 6.64823 11.5068L6.75 11.5H21.25H6.75ZM3.24929 4.5C3.93925 4.5 4.49858 5.05933 4.49858 5.74929C4.49858 6.43925 3.93925 6.99858 3.24929 6.99858C2.55933 6.99858 2 6.43925 2 5.74929C2 5.05933 2.55933 4.5 3.24929 4.5ZM6.75 5H21.25C21.6642 5 22 5.33579 22 5.75C22 6.1297 21.7178 6.44349 21.3518 6.49315L21.25 6.5H6.75C6.33579 6.5 6 6.16421 6 5.75C6 5.3703 6.28215 5.05651 6.64823 5.00685L6.75 5H21.25H6.75Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_speaker_2[] = {
    {0, "M15 4.24951C15 3.17089 13.7255 2.59866 12.9195 3.31534L8.42794 7.30861C8.29065 7.43067 8.11333 7.4981 7.92961 7.4981H4.25C3.00736 7.4981 2 8.50546 2 9.7481V14.246C2 15.4886 3.00736 16.496 4.25 16.496H7.92956C8.11329 16.496 8.29063 16.5634 8.42793 16.6855L12.9194 20.6792C13.7255 21.396 15 20.8238 15 19.7451V4.24951ZM9.4246 8.42962L13.5 4.8063V19.1883L9.42465 15.5646C9.01275 15.1983 8.48074 14.996 7.92956 14.996H4.25C3.83579 14.996 3.5 14.6602 3.5 14.246V9.7481C3.5 9.33388 3.83579 8.9981 4.25 8.9981H7.92961C8.48075 8.9981 9.01272 8.79581 9.4246 8.42962ZM18.9916 5.89684C19.3244 5.6503 19.7941 5.72028 20.0407 6.05313C21.2717 7.71521 22 9.77341 22 11.9995C22 14.2256 21.2717 16.2838 20.0407 17.9459C19.7941 18.2788 19.3244 18.3488 18.9916 18.1022C18.6587 17.8557 18.5888 17.386 18.8353 17.0531C19.8815 15.6406 20.5 13.8934 20.5 11.9995C20.5 10.1057 19.8815 8.35848 18.8353 6.94592C18.5888 6.61307 18.6587 6.14338 18.9916 5.89684ZM17.143 8.36884C17.5072 8.17165 17.9624 8.30709 18.1596 8.67135C18.6958 9.66196 19 10.7963 19 11.9995C19 13.2027 18.6958 14.3371 18.1596 15.3277C17.9624 15.6919 17.5072 15.8274 17.143 15.6302C16.7787 15.433 16.6432 14.9778 16.8404 14.6136C17.2609 13.8368 17.5 12.9472 17.5 11.9995C17.5 11.0518 17.2609 10.1622 16.8404 9.38544C16.6432 9.02118 16.7787 8.56603 17.143 8.36884Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_speaker_off[] = {
    {0, "M3.28034 2.21968C2.98745 1.92678 2.51257 1.92677 2.21968 2.21966C1.92678 2.51255 1.92677 2.98743 2.21966 3.28032L6.43782 7.49856H4.25C3.00736 7.49856 2 8.50592 2 9.74856V14.2465C2 15.4891 3.00736 16.4965 4.25 16.4965H7.92956C8.11329 16.4965 8.29063 16.5639 8.42793 16.686L12.9194 20.6797C13.7255 21.3965 15 20.8242 15 19.7456V16.0609L20.7194 21.7805C21.0123 22.0734 21.4872 22.0734 21.7801 21.7805C22.073 21.4876 22.073 21.0127 21.7801 20.7198L3.28034 2.21968ZM13.5 14.5609V19.1888L9.42465 15.565C9.01275 15.1988 8.48074 14.9965 7.92956 14.9965H4.25C3.83579 14.9965 3.5 14.6607 3.5 14.2465V9.74856C3.5 9.33435 3.83579 8.99856 4.25 8.99856H7.92961C7.93233 8.99856 7.93505 8.99856 7.93777 8.99855L13.5 14.5609ZM13.5 4.80677V10.3182L15 11.8182V4.24998C15 3.17136 13.7255 2.59913 12.9195 3.3158L9.52003 6.33813L10.5825 7.40062L13.5 4.80677ZM17.141 13.9592L18.279 15.0973C18.7408 14.1628 19 13.1107 19 12C19 10.7968 18.6958 9.66243 18.1596 8.67182C17.9624 8.30755 17.5072 8.17211 17.143 8.36931C16.7787 8.5665 16.6432 9.02165 16.8404 9.38591C17.2609 10.1627 17.5 11.0523 17.5 12C17.5 12.691 17.3729 13.3512 17.141 13.9592ZM19.3881 16.2064L20.4815 17.2998C21.4437 15.7631 22 13.9457 22 12C22 9.77388 21.2717 7.71568 20.0407 6.0536C19.7941 5.72075 19.3244 5.65077 18.9916 5.89731C18.6587 6.14384 18.5888 6.61353 18.8353 6.94639C19.8815 8.35894 20.5 10.1062 20.5 12C20.5 13.5311 20.0958 14.9663 19.3881 16.2064Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_arrow_download[] = {
    {0, "M18.2498 20.5009C18.664 20.5008 19 20.8365 19 21.2507C19 21.6649 18.6644 22.0008 18.2502 22.0009L5.25022 22.0047C4.836 22.0048 4.5 21.6691 4.5 21.2549C4.5 20.8407 4.83557 20.5048 5.24978 20.5047L18.2498 20.5009ZM11.6482 2.01271L11.75 2.00586C12.1297 2.00586 12.4435 2.28801 12.4932 2.65409L12.5 2.75586L12.499 16.4409L16.2208 12.7205C16.4871 12.4543 16.9038 12.4301 17.1974 12.648L17.2815 12.7206C17.5477 12.9869 17.5719 13.4036 17.354 13.6972L17.2814 13.7813L12.2837 18.7779C12.0176 19.044 11.6012 19.0683 11.3076 18.8507L11.2235 18.7782L6.22003 13.7816C5.92694 13.4889 5.92661 13.014 6.21931 12.7209C6.48539 12.4545 6.90204 12.43 7.1958 12.6477L7.27997 12.7202L10.999 16.4339L11 2.75586C11 2.37616 11.2822 2.06237 11.6482 2.01271L11.75 2.00586L11.6482 2.01271Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_full_screen_maximize[] = {
    {0, "M4.5 5.75C4.5 5.05964 5.05964 4.5 5.75 4.5H7.75C8.16421 4.5 8.5 4.16421 8.5 3.75C8.5 3.33579 8.16421 3 7.75 3H5.75C4.23122 3 3 4.23122 3 5.75V7.75C3 8.16421 3.33579 8.5 3.75 8.5C4.16421 8.5 4.5 8.16421 4.5 7.75V5.75ZM4.5 18.25C4.5 18.9404 5.05964 19.5 5.75 19.5H7.75C8.16421 19.5 8.5 19.8358 8.5 20.25C8.5 20.6642 8.16421 21 7.75 21H5.75C4.23122 21 3 19.7688 3 18.25V16.25C3 15.8358 3.33579 15.5 3.75 15.5C4.16421 15.5 4.5 15.8358 4.5 16.25V18.25ZM18.25 4.5C18.9404 4.5 19.5 5.05964 19.5 5.75V7.75C19.5 8.16421 19.8358 8.5 20.25 8.5C20.6642 8.5 21 8.16421 21 7.75V5.75C21 4.23122 19.7688 3 18.25 3H16.25C15.8358 3 15.5 3.33579 15.5 3.75C15.5 4.16421 15.8358 4.5 16.25 4.5H18.25ZM19.5 18.25C19.5 18.9404 18.9404 19.5 18.25 19.5H16.25C15.8358 19.5 15.5 19.8358 15.5 20.25C15.5 20.6642 15.8358 21 16.25 21H18.25C19.7688 21 21 19.7688 21 18.25V16.25C21 15.8358 20.6642 15.5 20.25 15.5C19.8358 15.5 19.5 15.8358 19.5 16.25V18.25Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kFluent_settings[] = {
    {0, "M12.0122 2.25C12.7462 2.25846 13.4773 2.34326 14.1937 2.50304C14.5064 2.57279 14.7403 2.83351 14.7758 3.15196L14.946 4.67881C15.0231 5.37986 15.615 5.91084 16.3206 5.91158C16.5103 5.91188 16.6979 5.87238 16.8732 5.79483L18.2738 5.17956C18.5651 5.05159 18.9055 5.12136 19.1229 5.35362C20.1351 6.43464 20.8889 7.73115 21.3277 9.14558C21.4223 9.45058 21.3134 9.78203 21.0564 9.9715L19.8149 10.8866C19.4607 11.1468 19.2516 11.56 19.2516 11.9995C19.2516 12.4389 19.4607 12.8521 19.8157 13.1129L21.0582 14.0283C21.3153 14.2177 21.4243 14.5492 21.3297 14.8543C20.8911 16.2685 20.1377 17.5649 19.1261 18.6461C18.9089 18.8783 18.5688 18.9483 18.2775 18.8206L16.8712 18.2045C16.4688 18.0284 16.0068 18.0542 15.6265 18.274C15.2463 18.4937 14.9933 18.8812 14.945 19.3177L14.7759 20.8444C14.741 21.1592 14.5122 21.4182 14.204 21.4915C12.7556 21.8361 11.2465 21.8361 9.79803 21.4915C9.48991 21.4182 9.26105 21.1592 9.22618 20.8444L9.05736 19.32C9.00777 18.8843 8.75434 18.498 8.37442 18.279C7.99451 18.06 7.5332 18.0343 7.1322 18.2094L5.72557 18.8256C5.43422 18.9533 5.09403 18.8833 4.87678 18.6509C3.86462 17.5685 3.11119 16.2705 2.6732 14.8548C2.57886 14.5499 2.68786 14.2186 2.94485 14.0293L4.18818 13.1133C4.54232 12.8531 4.75147 12.4399 4.75147 12.0005C4.75147 11.561 4.54232 11.1478 4.18771 10.8873L2.94516 9.97285C2.6878 9.78345 2.5787 9.45178 2.67337 9.14658C3.11212 7.73215 3.86594 6.43564 4.87813 5.35462C5.09559 5.12236 5.43594 5.05259 5.72724 5.18056L7.12762 5.79572C7.53056 5.97256 7.9938 5.94585 8.37577 5.72269C8.75609 5.50209 9.00929 5.11422 9.05817 4.67764L9.22824 3.15196C9.26376 2.83335 9.49786 2.57254 9.8108 2.50294C10.5281 2.34342 11.26 2.25865 12.0122 2.25ZM12.0124 3.7499C11.5583 3.75524 11.1056 3.79443 10.6578 3.86702L10.5489 4.84418C10.4471 5.75368 9.92003 6.56102 9.13042 7.01903C8.33597 7.48317 7.36736 7.53903 6.52458 7.16917L5.62629 6.77456C5.05436 7.46873 4.59914 8.25135 4.27852 9.09168L5.07632 9.67879C5.81513 10.2216 6.25147 11.0837 6.25147 12.0005C6.25147 12.9172 5.81513 13.7793 5.0771 14.3215L4.27805 14.9102C4.59839 15.752 5.05368 16.5361 5.626 17.2316L6.53113 16.8351C7.36923 16.4692 8.33124 16.5227 9.12353 16.9794C9.91581 17.4361 10.4443 18.2417 10.548 19.1526L10.657 20.1365C11.5466 20.2878 12.4555 20.2878 13.3451 20.1365L13.4541 19.1527C13.5549 18.2421 14.0828 17.4337 14.876 16.9753C15.6692 16.5168 16.6332 16.463 17.4728 16.8305L18.3772 17.2267C18.949 16.5323 19.4041 15.7495 19.7247 14.909L18.9267 14.3211C18.1879 13.7783 17.7516 12.9162 17.7516 11.9995C17.7516 11.0827 18.1879 10.2206 18.9258 9.67847L19.7227 9.09109C19.4021 8.25061 18.9468 7.46784 18.3748 6.77356L17.4783 7.16737C17.113 7.32901 16.7178 7.4122 16.3187 7.41158C14.849 7.41004 13.6155 6.30355 13.4551 4.84383L13.3462 3.8667C12.9007 3.7942 12.4526 3.75512 12.0124 3.7499ZM11.9997 8.24995C14.0708 8.24995 15.7497 9.92888 15.7497 12C15.7497 14.071 14.0708 15.75 11.9997 15.75C9.92863 15.75 8.2497 14.071 8.2497 12C8.2497 9.92888 9.92863 8.24995 11.9997 8.24995ZM11.9997 9.74995C10.7571 9.74995 9.7497 10.7573 9.7497 12C9.7497 13.2426 10.7571 14.25 11.9997 14.25C13.2423 14.25 14.2497 13.2426 14.2497 12C14.2497 10.7573 13.2423 9.74995 11.9997 9.74995Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconGlyph kIconsFluent[] = {
    {"folder_open", kFluent_folder_open, (int)(sizeof(kFluent_folder_open) / sizeof(kFluent_folder_open[0]))},
    {"play", kFluent_play, (int)(sizeof(kFluent_play) / sizeof(kFluent_play[0]))},
    {"pause", kFluent_pause, (int)(sizeof(kFluent_pause) / sizeof(kFluent_pause[0]))},
    {"rewind", kFluent_rewind, (int)(sizeof(kFluent_rewind) / sizeof(kFluent_rewind[0]))},
    {"fast_forward", kFluent_fast_forward, (int)(sizeof(kFluent_fast_forward) / sizeof(kFluent_fast_forward[0]))},
    {"gauge", kFluent_gauge, (int)(sizeof(kFluent_gauge) / sizeof(kFluent_gauge[0]))},
    {"music_note_2", kFluent_music_note_2, (int)(sizeof(kFluent_music_note_2) / sizeof(kFluent_music_note_2[0]))},
    {"closed_caption", kFluent_closed_caption, (int)(sizeof(kFluent_closed_caption) / sizeof(kFluent_closed_caption[0]))},
    {"translate", kFluent_translate, (int)(sizeof(kFluent_translate) / sizeof(kFluent_translate[0]))},
    {"text_bullet_list_ltr", kFluent_text_bullet_list_ltr, (int)(sizeof(kFluent_text_bullet_list_ltr) / sizeof(kFluent_text_bullet_list_ltr[0]))},
    {"speaker_2", kFluent_speaker_2, (int)(sizeof(kFluent_speaker_2) / sizeof(kFluent_speaker_2[0]))},
    {"speaker_off", kFluent_speaker_off, (int)(sizeof(kFluent_speaker_off) / sizeof(kFluent_speaker_off[0]))},
    {"arrow_download", kFluent_arrow_download, (int)(sizeof(kFluent_arrow_download) / sizeof(kFluent_arrow_download[0]))},
    {"full_screen_maximize", kFluent_full_screen_maximize, (int)(sizeof(kFluent_full_screen_maximize) / sizeof(kFluent_full_screen_maximize[0]))},
    {"settings", kFluent_settings, (int)(sizeof(kFluent_settings) / sizeof(kFluent_settings[0]))},
};
static const SvgIconElement kPhosphor_folder_open[] = {
    {0, "M245,110.64A16,16,0,0,0,232,104H216V88a16,16,0,0,0-16-16H130.67L102.94,51.2a16.14,16.14,0,0,0-9.6-3.2H40A16,16,0,0,0,24,64V208h0a8,8,0,0,0,8,8H211.1a8,8,0,0,0,7.59-5.47l28.49-85.47A16.05,16.05,0,0,0,245,110.64ZM93.34,64,123.2,86.4A8,8,0,0,0,128,88h72v16H69.77a16,16,0,0,0-15.18,10.94L40,158.7V64Zm112,136H43.1l26.67-80H232Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_play[] = {
    {0, "M232.4,114.49,88.32,26.35a16,16,0,0,0-16.2-.3A15.86,15.86,0,0,0,64,39.87V216.13A15.94,15.94,0,0,0,80,232a16.07,16.07,0,0,0,8.36-2.35L232.4,141.51a15.81,15.81,0,0,0,0-27ZM80,215.94V40l143.83,88Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_pause[] = {
    {0, "M200,32H160a16,16,0,0,0-16,16V208a16,16,0,0,0,16,16h40a16,16,0,0,0,16-16V48A16,16,0,0,0,200,32Zm0,176H160V48h40ZM96,32H56A16,16,0,0,0,40,48V208a16,16,0,0,0,16,16H96a16,16,0,0,0,16-16V48A16,16,0,0,0,96,32Zm0,176H56V48H96Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_rewind[] = {
    {0, "M223.77,58a16,16,0,0,0-16.25.53L128,109.14V71.84A15.91,15.91,0,0,0,103.52,58.5L15.33,114.66a15.8,15.8,0,0,0,0,26.68l88.19,56.16A15.91,15.91,0,0,0,128,184.16v-37.3l79.52,50.64A15.91,15.91,0,0,0,232,184.16V71.84A15.83,15.83,0,0,0,223.77,58ZM112,183.93,24.18,128,112,72.06Zm104,0L128.18,128,216,72.06Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_fast_forward[] = {
    {0, "M248.67,114.66,160.48,58.5A15.91,15.91,0,0,0,136,71.84v37.3L56.48,58.5A15.91,15.91,0,0,0,32,71.84V184.16A15.92,15.92,0,0,0,56.48,197.5L136,146.86v37.3a15.92,15.92,0,0,0,24.48,13.34l88.19-56.16a15.8,15.8,0,0,0,0-26.68ZM48,183.94V72.07L135.82,128Zm104,0V72.07L239.82,128Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_gauge[] = {
    {0, "M207.06,72.67A111.24,111.24,0,0,0,128,40h-.4C66.07,40.21,16,91,16,153.13V176a16,16,0,0,0,16,16H224a16,16,0,0,0,16-16V152A111.25,111.25,0,0,0,207.06,72.67ZM224,176H119.71l54.76-75.3a8,8,0,0,0-12.94-9.42L99.92,176H32V153.13c0-3.08.15-6.12.43-9.13H56a8,8,0,0,0,0-16H35.27c10.32-38.86,44-68.24,84.73-71.66V80a8,8,0,0,0,16,0V56.33A96.14,96.14,0,0,1,221,128H200a8,8,0,0,0,0,16h23.67c.21,2.65.33,5.31.33,8Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_music_note[] = {
    {0, "M210.3,56.34l-80-24A8,8,0,0,0,120,40V148.26A48,48,0,1,0,136,184V98.75l69.7,20.91A8,8,0,0,0,216,112V64A8,8,0,0,0,210.3,56.34ZM88,216a32,32,0,1,1,32-32A32,32,0,0,1,88,216ZM200,101.25l-64-19.2V50.75L200,70Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_closed_captioning[] = {
    {0, "M224,48H32A16,16,0,0,0,16,64V192a16,16,0,0,0,16,16H224a16,16,0,0,0,16-16V64A16,16,0,0,0,224,48Zm0,144H32V64H224V192ZM118.92,151.71A8,8,0,0,1,116,162.64a40,40,0,1,1,0-69.28,8,8,0,1,1-8,13.85,24,24,0,1,0,0,41.58A8,8,0,0,1,118.92,151.71Zm80,0A8,8,0,0,1,196,162.64a40,40,0,1,1,0-69.28,8,8,0,1,1-8,13.85,24,24,0,1,0,0,41.58A8,8,0,0,1,198.92,151.71Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_translate[] = {
    {0, "M247.15,212.42l-56-112a8,8,0,0,0-14.31,0l-21.71,43.43A88,88,0,0,1,108,126.93,103.65,103.65,0,0,0,135.69,64H160a8,8,0,0,0,0-16H104V32a8,8,0,0,0-16,0V48H32a8,8,0,0,0,0,16h87.63A87.76,87.76,0,0,1,96,116.35a87.74,87.74,0,0,1-19-31,8,8,0,1,0-15.08,5.34A103.63,103.63,0,0,0,84,127a87.55,87.55,0,0,1-52,17,8,8,0,0,0,0,16,103.46,103.46,0,0,0,64-22.08,104.18,104.18,0,0,0,51.44,21.31l-26.6,53.19a8,8,0,0,0,14.31,7.16L148.94,192h70.11l13.79,27.58A8,8,0,0,0,240,224a8,8,0,0,0,7.15-11.58ZM156.94,176,184,121.89,211.05,176Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_playlist[] = {
    {0, "M32,64a8,8,0,0,1,8-8H216a8,8,0,0,1,0,16H40A8,8,0,0,1,32,64Zm8,72H160a8,8,0,0,0,0-16H40a8,8,0,0,0,0,16Zm72,48H40a8,8,0,0,0,0,16h72a8,8,0,0,0,0-16Zm135.66-57.7a8,8,0,0,1-10,5.36L208,122.75V192a32.05,32.05,0,1,1-16-27.69V112a8,8,0,0,1,10.3-7.66l40,12A8,8,0,0,1,247.66,126.3ZM192,192a16,16,0,1,0-16,16A16,16,0,0,0,192,192Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_speaker_high[] = {
    {0, "M155.51,24.81a8,8,0,0,0-8.42.88L77.25,80H32A16,16,0,0,0,16,96v64a16,16,0,0,0,16,16H77.25l69.84,54.31A8,8,0,0,0,160,224V32A8,8,0,0,0,155.51,24.81ZM32,96H72v64H32ZM144,207.64,88,164.09V91.91l56-43.55Zm54-106.08a40,40,0,0,1,0,52.88,8,8,0,0,1-12-10.58,24,24,0,0,0,0-31.72,8,8,0,0,1,12-10.58ZM248,128a79.9,79.9,0,0,1-20.37,53.34,8,8,0,0,1-11.92-10.67,64,64,0,0,0,0-85.33,8,8,0,1,1,11.92-10.67A79.83,79.83,0,0,1,248,128Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_speaker_slash[] = {
    {0, "M53.92,34.62A8,8,0,1,0,42.08,45.38L73.55,80H32A16,16,0,0,0,16,96v64a16,16,0,0,0,16,16H77.25l69.84,54.31A8,8,0,0,0,160,224V175.09l42.08,46.29a8,8,0,1,0,11.84-10.76ZM32,96H72v64H32ZM144,207.64,88,164.09V95.89l56,61.6Zm42-63.77a24,24,0,0,0,0-31.72,8,8,0,1,1,12-10.57,40,40,0,0,1,0,52.88,8,8,0,0,1-12-10.59Zm-80.16-76a8,8,0,0,1,1.4-11.23l39.85-31A8,8,0,0,1,160,32v74.83a8,8,0,0,1-16,0V48.36l-26.94,21A8,8,0,0,1,105.84,67.91ZM248,128a79.9,79.9,0,0,1-20.37,53.34,8,8,0,0,1-11.92-10.67,64,64,0,0,0,0-85.33,8,8,0,1,1,11.92-10.67A79.83,79.83,0,0,1,248,128Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_download[] = {
    {0, "M240,136v64a16,16,0,0,1-16,16H32a16,16,0,0,1-16-16V136a16,16,0,0,1,16-16H72a8,8,0,0,1,0,16H32v64H224V136H184a8,8,0,0,1,0-16h40A16,16,0,0,1,240,136Zm-117.66-2.34a8,8,0,0,0,11.32,0l48-48a8,8,0,0,0-11.32-11.32L136,108.69V24a8,8,0,0,0-16,0v84.69L85.66,74.34A8,8,0,0,0,74.34,85.66ZM200,168a12,12,0,1,0-12,12A12,12,0,0,0,200,168Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_corners_out[] = {
    {0, "M216,48V88a8,8,0,0,1-16,0V56H168a8,8,0,0,1,0-16h40A8,8,0,0,1,216,48ZM88,200H56V168a8,8,0,0,0-16,0v40a8,8,0,0,0,8,8H88a8,8,0,0,0,0-16Zm120-40a8,8,0,0,0-8,8v32H168a8,8,0,0,0,0,16h40a8,8,0,0,0,8-8V168A8,8,0,0,0,208,160ZM88,40H48a8,8,0,0,0-8,8V88a8,8,0,0,0,16,0V56H88a8,8,0,0,0,0-16Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconElement kPhosphor_gear[] = {
    {0, "M128,80a48,48,0,1,0,48,48A48.05,48.05,0,0,0,128,80Zm0,80a32,32,0,1,1,32-32A32,32,0,0,1,128,160Zm88-29.84q.06-2.16,0-4.32l14.92-18.64a8,8,0,0,0,1.48-7.06,107.21,107.21,0,0,0-10.88-26.25,8,8,0,0,0-6-3.93l-23.72-2.64q-1.48-1.56-3-3L186,40.54a8,8,0,0,0-3.94-6,107.71,107.71,0,0,0-26.25-10.87,8,8,0,0,0-7.06,1.49L130.16,40Q128,40,125.84,40L107.2,25.11a8,8,0,0,0-7.06-1.48A107.6,107.6,0,0,0,73.89,34.51a8,8,0,0,0-3.93,6L67.32,64.27q-1.56,1.49-3,3L40.54,70a8,8,0,0,0-6,3.94,107.71,107.71,0,0,0-10.87,26.25,8,8,0,0,0,1.49,7.06L40,125.84Q40,128,40,130.16L25.11,148.8a8,8,0,0,0-1.48,7.06,107.21,107.21,0,0,0,10.88,26.25,8,8,0,0,0,6,3.93l23.72,2.64q1.49,1.56,3,3L70,215.46a8,8,0,0,0,3.94,6,107.71,107.71,0,0,0,26.25,10.87,8,8,0,0,0,7.06-1.49L125.84,216q2.16.06,4.32,0l18.64,14.92a8,8,0,0,0,7.06,1.48,107.21,107.21,0,0,0,26.25-10.88,8,8,0,0,0,3.93-6l2.64-23.72q1.56-1.48,3-3L215.46,186a8,8,0,0,0,6-3.94,107.71,107.71,0,0,0,10.87-26.25,8,8,0,0,0-1.49-7.06Zm-16.1-6.5a73.93,73.93,0,0,1,0,8.68,8,8,0,0,0,1.74,5.48l14.19,17.73a91.57,91.57,0,0,1-6.23,15L187,173.11a8,8,0,0,0-5.1,2.64,74.11,74.11,0,0,1-6.14,6.14,8,8,0,0,0-2.64,5.1l-2.51,22.58a91.32,91.32,0,0,1-15,6.23l-17.74-14.19a8,8,0,0,0-5-1.75h-.48a73.93,73.93,0,0,1-8.68,0,8,8,0,0,0-5.48,1.74L100.45,215.8a91.57,91.57,0,0,1-15-6.23L82.89,187a8,8,0,0,0-2.64-5.1,74.11,74.11,0,0,1-6.14-6.14,8,8,0,0,0-5.1-2.64L46.43,170.6a91.32,91.32,0,0,1-6.23-15l14.19-17.74a8,8,0,0,0,1.74-5.48,73.93,73.93,0,0,1,0-8.68,8,8,0,0,0-1.74-5.48L40.2,100.45a91.57,91.57,0,0,1,6.23-15L69,82.89a8,8,0,0,0,5.1-2.64,74.11,74.11,0,0,1,6.14-6.14A8,8,0,0,0,82.89,69L85.4,46.43a91.32,91.32,0,0,1,15-6.23l17.74,14.19a8,8,0,0,0,5.48,1.74,73.93,73.93,0,0,1,8.68,0,8,8,0,0,0,5.48-1.74L155.55,40.2a91.57,91.57,0,0,1,15,6.23L173.11,69a8,8,0,0,0,2.64,5.1,74.11,74.11,0,0,1,6.14,6.14,8,8,0,0,0,5.1,2.64l22.58,2.51a91.32,91.32,0,0,1,6.23,15l-14.19,17.74A8,8,0,0,0,199.87,123.66Z", 0, 0, 0, 0, 0, 0},
};
static const SvgIconGlyph kIconsPhosphor[] = {
    {"folder-open", kPhosphor_folder_open, (int)(sizeof(kPhosphor_folder_open) / sizeof(kPhosphor_folder_open[0]))},
    {"play", kPhosphor_play, (int)(sizeof(kPhosphor_play) / sizeof(kPhosphor_play[0]))},
    {"pause", kPhosphor_pause, (int)(sizeof(kPhosphor_pause) / sizeof(kPhosphor_pause[0]))},
    {"rewind", kPhosphor_rewind, (int)(sizeof(kPhosphor_rewind) / sizeof(kPhosphor_rewind[0]))},
    {"fast-forward", kPhosphor_fast_forward, (int)(sizeof(kPhosphor_fast_forward) / sizeof(kPhosphor_fast_forward[0]))},
    {"gauge", kPhosphor_gauge, (int)(sizeof(kPhosphor_gauge) / sizeof(kPhosphor_gauge[0]))},
    {"music-note", kPhosphor_music_note, (int)(sizeof(kPhosphor_music_note) / sizeof(kPhosphor_music_note[0]))},
    {"closed-captioning", kPhosphor_closed_captioning, (int)(sizeof(kPhosphor_closed_captioning) / sizeof(kPhosphor_closed_captioning[0]))},
    {"translate", kPhosphor_translate, (int)(sizeof(kPhosphor_translate) / sizeof(kPhosphor_translate[0]))},
    {"playlist", kPhosphor_playlist, (int)(sizeof(kPhosphor_playlist) / sizeof(kPhosphor_playlist[0]))},
    {"speaker-high", kPhosphor_speaker_high, (int)(sizeof(kPhosphor_speaker_high) / sizeof(kPhosphor_speaker_high[0]))},
    {"speaker-slash", kPhosphor_speaker_slash, (int)(sizeof(kPhosphor_speaker_slash) / sizeof(kPhosphor_speaker_slash[0]))},
    {"download", kPhosphor_download, (int)(sizeof(kPhosphor_download) / sizeof(kPhosphor_download[0]))},
    {"corners-out", kPhosphor_corners_out, (int)(sizeof(kPhosphor_corners_out) / sizeof(kPhosphor_corners_out[0]))},
    {"gear", kPhosphor_gear, (int)(sizeof(kPhosphor_gear) / sizeof(kPhosphor_gear[0]))},
};

// Icon set registry: color theme (kThemes) and icon set are
// independent choices; g_iconSetIndex is what is shown now
// (settings preview may differ from the saved set until 확인).
struct IconSetDef {
    const char* id;
    const wchar_t* label;
    const SvgIconGlyph* glyphs;
    int glyphCount;
    bool fill;          // true: fill paths; false: stroke paths
    double viewSize;    // square viewBox size (24 or 256)
    double strokeWidth; // in viewBox units (stroke sets)
};
static const IconSetDef kIconSets[] = {
    {"lucide", L"Lucide", kIconsLucide,
     (int)(sizeof(kIconsLucide) / sizeof(kIconsLucide[0])), false,
     24.0, 2.0},
    {"tabler", L"Tabler", kIconsTabler,
     (int)(sizeof(kIconsTabler) / sizeof(kIconsTabler[0])), false,
     24.0, 2.0},
    {"fluent", L"Fluent (Microsoft)", kIconsFluent,
     (int)(sizeof(kIconsFluent) / sizeof(kIconsFluent[0])), true,
     24.0, 0.0},
    {"phosphor", L"Phosphor", kIconsPhosphor,
     (int)(sizeof(kIconsPhosphor) / sizeof(kIconsPhosphor[0])), true,
     256.0, 0.0},
};
static const int kIconSetCount =
    (int)(sizeof(kIconSets) / sizeof(kIconSets[0]));
static int g_iconSetIndex = 0;  // currently displayed (preview incl.)
static int IconSetIndexFromName(const std::string& name) {
    for (int i = 0; i < kIconSetCount; i++)
        if (name == kIconSets[i].id) return i;
    return 0;
}
static const IconSetDef& CurrentIconSet() {
    return kIconSets[std::clamp(g_iconSetIndex, 0, kIconSetCount - 1)];
}
struct SvgPoint {
    double x = 0, y = 0;
};
static SvgPoint SvgAdd(SvgPoint a, SvgPoint b) {
    return {a.x + b.x, a.y + b.y};
}
static Gdiplus::PointF SvgPt(SvgPoint p) {
    return Gdiplus::PointF((float)p.x, (float)p.y);
}
// SVG elliptical arc (endpoint parameterization) -> cubic segments.
static void AddSvgArc(Gdiplus::GraphicsPath& path, SvgPoint from,
                      SvgPoint to, double rx, double ry, double rotDeg,
                      bool largeArc, bool sweep) {
    if (rx <= 0 || ry <= 0 ||
        (std::fabs(from.x - to.x) < 1e-9 &&
         std::fabs(from.y - to.y) < 1e-9)) {
        path.AddLine(SvgPt(from), SvgPt(to));
        return;
    }
    const double pi = 3.14159265358979323846;
    double phi = rotDeg * pi / 180.0;
    double cosPhi = std::cos(phi), sinPhi = std::sin(phi);
    double dx = (from.x - to.x) / 2.0, dy = (from.y - to.y) / 2.0;
    double x1 = cosPhi * dx + sinPhi * dy;
    double y1 = -sinPhi * dx + cosPhi * dy;
    double lambda = x1 * x1 / (rx * rx) + y1 * y1 / (ry * ry);
    if (lambda > 1.0) {
        double s = std::sqrt(lambda);
        rx *= s;
        ry *= s;
    }
    double num = rx * rx * ry * ry - rx * rx * y1 * y1 -
                 ry * ry * x1 * x1;
    double den = rx * rx * y1 * y1 + ry * ry * x1 * x1;
    double co = den > 0 ? std::sqrt(std::max(0.0, num / den)) : 0.0;
    if (largeArc == sweep) co = -co;
    double cx1 = co * rx * y1 / ry;
    double cy1 = -co * ry * x1 / rx;
    SvgPoint center{cosPhi * cx1 - sinPhi * cy1 + (from.x + to.x) / 2.0,
                    sinPhi * cx1 + cosPhi * cy1 + (from.y + to.y) / 2.0};
    auto angleOf = [](double x, double y) { return std::atan2(y, x); };
    double ux = (x1 - cx1) / rx, uy = (y1 - cy1) / ry;
    double vx = (-x1 - cx1) / rx, vy = (-y1 - cy1) / ry;
    double theta1 = angleOf(ux, uy);
    double dTheta = angleOf(ux * vx + uy * vy, ux * vy - uy * vx);
    if (!sweep && dTheta > 0) dTheta -= 2.0 * pi;
    if (sweep && dTheta < 0) dTheta += 2.0 * pi;
    int segments = std::max(
        1, (int)std::ceil(std::fabs(dTheta) / (pi / 2.0)));
    double delta = dTheta / segments;
    double kappa = 4.0 / 3.0 * std::tan(delta / 4.0);
    auto pointAt = [&](double t) {
        double ex = rx * std::cos(t), ey = ry * std::sin(t);
        return SvgPoint{center.x + cosPhi * ex - sinPhi * ey,
                        center.y + sinPhi * ex + cosPhi * ey};
    };
    auto derivAt = [&](double t) {
        double ex = -rx * std::sin(t), ey = ry * std::cos(t);
        return SvgPoint{cosPhi * ex - sinPhi * ey,
                        sinPhi * ex + cosPhi * ey};
    };
    SvgPoint p0 = from;
    for (int i = 0; i < segments; i++) {
        double t1 = theta1 + i * delta;
        double t2 = t1 + delta;
        SvgPoint p3 = (i == segments - 1) ? to : pointAt(t2);
        SvgPoint d1 = derivAt(t1), d2 = derivAt(t2);
        SvgPoint p1{p0.x + kappa * d1.x, p0.y + kappa * d1.y};
        SvgPoint p2{p3.x - kappa * d2.x, p3.y - kappa * d2.y};
        path.AddBezier(SvgPt(p0), SvgPt(p1), SvgPt(p2), SvgPt(p3));
        p0 = p3;
    }
}
// Minimal SVG path parser for the Lucide path data above
// (M/L/H/V/C/S/Q/T/A/Z, absolute and relative, implicit repeats).
static void AddSvgPath(Gdiplus::GraphicsPath& path, const char* d) {
    const char* p = d;
    char cmd = 0;
    SvgPoint cur{}, start{}, prevCubic{}, prevQuad{};
    bool hasCubic = false, hasQuad = false, figureOpen = false;
    auto skipSep = [&]() {
        while (*p == ' ' || *p == ',' || *p == 9 || *p == 10 ||
               *p == 13)
            p++;
    };
    auto readNum = [&](double& v) {
        skipSep();
        if (!*p || std::isalpha((unsigned char)*p)) return false;
        char* end = nullptr;
        v = std::strtod(p, &end);
        if (end == p) return false;
        p = end;
        return true;
    };
    auto moveTo = [&](SvgPoint pt) {
        if (path.GetPointCount() > 0) path.StartFigure();
        cur = start = pt;
        figureOpen = true;
        hasCubic = hasQuad = false;
    };
    auto lineTo = [&](SvgPoint pt) {
        if (!figureOpen) moveTo(cur);
        path.AddLine(SvgPt(cur), SvgPt(pt));
        cur = pt;
        hasCubic = hasQuad = false;
    };
    while (true) {
        skipSep();
        if (!*p) break;
        if (std::isalpha((unsigned char)*p)) {
            cmd = *p++;
        } else if (!cmd) {
            break;
        }
        bool rel = std::islower((unsigned char)cmd) != 0;
        char up = (char)std::toupper((unsigned char)cmd);
        double a, b, c, e, f, g;
        if (up == 'Z') {
            if (figureOpen) path.CloseFigure();
            cur = start;
            figureOpen = false;
            hasCubic = hasQuad = false;
            cmd = 0;
        } else if (up == 'M') {
            if (!readNum(a) || !readNum(b)) break;
            SvgPoint pt{a, b};
            if (rel) pt = SvgAdd(cur, pt);
            moveTo(pt);
            cmd = rel ? 'l' : 'L';  // implicit pairs are linetos
        } else if (up == 'L') {
            if (!readNum(a) || !readNum(b)) break;
            SvgPoint pt{a, b};
            if (rel) pt = SvgAdd(cur, pt);
            lineTo(pt);
        } else if (up == 'H') {
            if (!readNum(a)) break;
            lineTo({rel ? cur.x + a : a, cur.y});
        } else if (up == 'V') {
            if (!readNum(a)) break;
            lineTo({cur.x, rel ? cur.y + a : a});
        } else if (up == 'C') {
            if (!readNum(a) || !readNum(b) || !readNum(c) ||
                !readNum(e) || !readNum(f) || !readNum(g))
                break;
            SvgPoint c1{a, b}, c2{c, e}, pt{f, g};
            if (rel) {
                c1 = SvgAdd(cur, c1);
                c2 = SvgAdd(cur, c2);
                pt = SvgAdd(cur, pt);
            }
            if (!figureOpen) moveTo(cur);
            path.AddBezier(SvgPt(cur), SvgPt(c1), SvgPt(c2), SvgPt(pt));
            cur = pt;
            prevCubic = c2;
            hasCubic = true;
            hasQuad = false;
        } else if (up == 'S') {
            if (!readNum(a) || !readNum(b) || !readNum(c) ||
                !readNum(e))
                break;
            SvgPoint c1 = hasCubic
                              ? SvgPoint{2 * cur.x - prevCubic.x,
                                         2 * cur.y - prevCubic.y}
                              : cur;
            SvgPoint c2{a, b}, pt{c, e};
            if (rel) {
                c2 = SvgAdd(cur, c2);
                pt = SvgAdd(cur, pt);
            }
            if (!figureOpen) moveTo(cur);
            path.AddBezier(SvgPt(cur), SvgPt(c1), SvgPt(c2), SvgPt(pt));
            cur = pt;
            prevCubic = c2;
            hasCubic = true;
            hasQuad = false;
        } else if (up == 'Q') {
            if (!readNum(a) || !readNum(b) || !readNum(c) ||
                !readNum(e))
                break;
            SvgPoint q{a, b}, pt{c, e};
            if (rel) {
                q = SvgAdd(cur, q);
                pt = SvgAdd(cur, pt);
            }
            SvgPoint c1{cur.x + 2.0 / 3.0 * (q.x - cur.x),
                        cur.y + 2.0 / 3.0 * (q.y - cur.y)};
            SvgPoint c2{pt.x + 2.0 / 3.0 * (q.x - pt.x),
                        pt.y + 2.0 / 3.0 * (q.y - pt.y)};
            if (!figureOpen) moveTo(cur);
            path.AddBezier(SvgPt(cur), SvgPt(c1), SvgPt(c2), SvgPt(pt));
            cur = pt;
            prevQuad = q;
            hasQuad = true;
            hasCubic = false;
        } else if (up == 'T') {
            if (!readNum(a) || !readNum(b)) break;
            SvgPoint q = hasQuad ? SvgPoint{2 * cur.x - prevQuad.x,
                                            2 * cur.y - prevQuad.y}
                                 : cur;
            SvgPoint pt{a, b};
            if (rel) pt = SvgAdd(cur, pt);
            SvgPoint c1{cur.x + 2.0 / 3.0 * (q.x - cur.x),
                        cur.y + 2.0 / 3.0 * (q.y - cur.y)};
            SvgPoint c2{pt.x + 2.0 / 3.0 * (q.x - pt.x),
                        pt.y + 2.0 / 3.0 * (q.y - pt.y)};
            if (!figureOpen) moveTo(cur);
            path.AddBezier(SvgPt(cur), SvgPt(c1), SvgPt(c2), SvgPt(pt));
            cur = pt;
            prevQuad = q;
            hasQuad = true;
            hasCubic = false;
        } else if (up == 'A') {
            double rx, ry, rot, large, sweep;
            if (!readNum(rx) || !readNum(ry) || !readNum(rot) ||
                !readNum(large) || !readNum(sweep) || !readNum(a) ||
                !readNum(b))
                break;
            SvgPoint pt{a, b};
            if (rel) pt = SvgAdd(cur, pt);
            if (!figureOpen) moveTo(cur);
            AddSvgArc(path, cur, pt, rx, ry, rot, large != 0,
                      sweep != 0);
            cur = pt;
            hasCubic = hasQuad = false;
        } else {
            break;  // unknown command: stop rather than guess
        }
    }
}
static void AddSvgIconElement(Gdiplus::GraphicsPath& path,
                             const SvgIconElement& el) {
    if (path.GetPointCount() > 0) path.StartFigure();
    if (el.type == 0) {
        AddSvgPath(path, el.path);
    } else if (el.type == 1) {
        float x = (float)el.x, y = (float)el.y;
        float w = (float)el.w, h = (float)el.h;
        float rx = (float)el.rx, ry = (float)el.ry;
        if (rx <= 0 || ry <= 0) {
            path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        } else {
            path.AddArc(x, y, 2 * rx, 2 * ry, 180.0f, 90.0f);
            path.AddLine(x + rx, y, x + w - rx, y);
            path.AddArc(x + w - 2 * rx, y, 2 * rx, 2 * ry, 270.0f,
                        90.0f);
            path.AddLine(x + w, y + ry, x + w, y + h - ry);
            path.AddArc(x + w - 2 * rx, y + h - 2 * ry, 2 * rx, 2 * ry,
                        0.0f, 90.0f);
            path.AddLine(x + w - rx, y + h, x + rx, y + h);
            path.AddArc(x, y + h - 2 * ry, 2 * rx, 2 * ry, 90.0f,
                        90.0f);
            path.CloseFigure();
        }
    } else if (el.type == 2) {
        float r = (float)el.w;
        path.AddEllipse((float)el.x - r, (float)el.y - r, 2 * r, 2 * r);
    }
}
static void DrawBarIcon(HDC dc, const RECT& rc, BarIcon icon,
                        COLORREF color, int dpi,
                        COLORREF bgColor = RGB(0, 0, 0)) {
    (void)bgColor;  // vector icons need no background punch-out
    if (icon == ICON_NONE) return;
    const IconSetDef& set = CurrentIconSet();
    int index = (int)icon - 1;
    if (index < 0 || index >= set.glyphCount) return;
    const SvgIconGlyph& def = set.glyphs[index];
    Gdiplus::GraphicsPath path(Gdiplus::FillModeWinding);
    for (int i = 0; i < def.count; i++)
        AddSvgIconElement(path, def.elements[i]);
    int box = std::min({(int)(rc.right - rc.left),
                        (int)(rc.bottom - rc.top), DpiScale(22, dpi)});
    if (box < 8) box = 8;
    float scale = (float)(box / set.viewSize);
    float cx = (rc.left + rc.right) / 2.0f;
    float cy = (rc.top + rc.bottom) / 2.0f;
    Gdiplus::Graphics graphics(dc);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    graphics.TranslateTransform(cx, cy);
    graphics.ScaleTransform(scale, scale);
    float half = (float)(set.viewSize / 2.0);
    graphics.TranslateTransform(-half, -half);
    Gdiplus::Color col(255, GetRValue(color), GetGValue(color),
                       GetBValue(color));
    if (set.fill) {
        Gdiplus::SolidBrush brush(col);
        graphics.FillPath(&brush, &path);
    } else {
        Gdiplus::Pen pen(col, (float)set.strokeWidth);
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        pen.SetLineJoin(Gdiplus::LineJoinRound);
        graphics.DrawPath(&pen, &path);
    }
}
// One main-bar button (v2.0.29): flat pill, hover wash, accent
// toggle/pressed, muted toggle-off, rounded focus ring (no dotted
// focus rect), text optically centered. Shared by WM_DRAWITEM and
// the selftest design capture so what is tested is what ships.
static void DrawBarButton(HDC dc, const RECT& rc, BarIcon icon,
                          const wchar_t* text, bool accent,
                          bool mutedToggle, bool pressed, bool hover,
                          bool disabled, bool focused,
                          const ThemePalette& t, int dpi, HFONT font) {
    COLORREF bgColor = pressed ? MixColor(t.accent, RGB(0, 0, 0), 0.14)
                       : accent ? t.accent
                       : mutedToggle ? t.toggleOffBg
                       : hover ? MixColor(t.barBg, t.barText, 0.13)
                               : t.barBg;
    COLORREF fgColor = pressed || accent ? t.accentText
                       : mutedToggle ? t.toggleOffText
                                     : t.barText;
    if (disabled) fgColor = MixColor(t.barBg, t.barText, 0.38);
    HBRUSH barBg = CreateSolidBrush(t.barBg);
    FillRect(dc, &rc, barBg);
    DeleteObject(barBg);
    RECT pill = rc;
    InflateRect(&pill, -std::max(1, DpiScale(1, dpi)),
                -std::max(2, DpiScale(2, dpi)));
    int radius = std::max(8, DpiScale(10, dpi));
    HBRUSH bg = CreateSolidBrush(bgColor);
    HPEN oldPen = (HPEN)SelectObject(dc, GetStockObject(NULL_PEN));
    HBRUSH oldBrush = (HBRUSH)SelectObject(dc, bg);
    RoundRect(dc, pill.left, pill.top, pill.right, pill.bottom,
              radius, radius);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(bg);
    if (icon != ICON_NONE && text && text[0]) {
        // Icon + label (speed/CC/번역): center the pair as one group.
        if (font) SelectObject(dc, font);
        SIZE ts{};
        GetTextExtentPoint32W(dc, text, (int)wcslen(text), &ts);
        int iconBox = DpiScale(18, dpi);
        int gap = DpiScale(5, dpi);
        int total = iconBox + gap + (int)ts.cx;
        int startX = (rc.left + rc.right - total) / 2;
        int cy = (rc.top + rc.bottom) / 2;
        RECT iconRc{startX, cy - iconBox / 2, startX + iconBox,
                    cy - iconBox / 2 + iconBox};
        DrawBarIcon(dc, iconRc, icon, fgColor, dpi, bgColor);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, fgColor);
        RECT tr{startX + iconBox + gap, rc.top + std::max(1, DpiScale(1, dpi)),
                rc.right, rc.bottom};
        DrawTextW(dc, text, -1, &tr,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    } else if (icon != ICON_NONE) {
        DrawBarIcon(dc, rc, icon, fgColor, dpi, bgColor);
    } else if (text && text[0]) {
        if (font) SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, fgColor);
        RECT tr = rc;
        // Malgun's line box carries more leading above the glyphs;
        // nudge 1px down so text sits on the optical center.
        tr.top += std::max(1, DpiScale(1, dpi));
        DrawTextW(dc, text, -1, &tr,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    if (focused && !disabled) {
        RECT fr = pill;
        InflateRect(&fr, -std::max(1, DpiScale(1, dpi)),
                    -std::max(1, DpiScale(1, dpi)));
        LOGBRUSH lb{BS_SOLID, t.accent, 0};
        HPEN ring = ExtCreatePen(PS_SOLID | PS_GEOMETRIC |
                                     PS_ENDCAP_ROUND | PS_JOIN_ROUND,
                                 std::max(2, DpiScale(2, dpi)), &lb, 0,
                                 nullptr);
        HPEN op = (HPEN)SelectObject(dc, ring);
        HBRUSH ob = (HBRUSH)SelectObject(dc, GetStockObject(NULL_BRUSH));
        RoundRect(dc, fr.left, fr.top, fr.right, fr.bottom,
                  radius, radius);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(ring);
    }
}

static const int kSubDelayLimitMs = 60000;  // editor align can need >5s (v2.0.27)
struct Settings {
    double volume = 0.8;
    bool muted = false;
    int skipSec = 10;          // 5 / 10 / 30
    bool captionOn = true;     // Chrome live caption on/off (main-bar toggle)
    // No sound-output option (v2.0.30, user): sound always comes from
    // the player (native mpv); Chrome only listens at caption-minimum
    // volume while captions are on. A legacy "soundOutput" key in
    // settings.ini is ignored on load and dropped on the next save.
    bool ccOn = true;
    int fileAssoc = -1;        // legacy: -1 never chosen, 0 none, 1 some registered
    // 일반
    int startMode = 0;         // 0 empty, 1 last file, 2 open-file dialog
    bool recentOn = true;
    bool updateAuto = true;
    bool singleInstance = true;
    bool trayMinimize = false;  // 최소화 시 시스템 트레이 (기본 꺼짐)
    // 재생
    double defaultRate = 1.0;
    bool resumePos = true;     // remember position per file
    int repeatMode = 0;        // 0 none (playlist once), 1 one file, 2 all
    bool shuffle = false;      // 끝나면 무작위 다음 파일
    // 영상
    int aspectMode = 0;        // 0 original, 1 16:9, 2 4:3, 3 fill (stretch)
    int rotation = 0;          // 0/90/180/270
    int brightness = 0;        // -100..100 (mpv)
    int contrast = 0;
    int saturation = 0;
    int gamma = 0;             // -100..100 (mpv)
    bool flipH = false;        // 좌우 반전 (vf hflip)
    bool flipV = false;        // 상하 반전 (vf vflip)
    bool deinterlace = false;
    int toneMapping = 0;       // HDR: 0 auto 1 clip 2 mobius 3 hable 4 reinhard
    // 소리
    // 오디오 출력장치 (v2.0.32, user): mpv audio-device name.
    // "auto" follows the system default device; a "wasapi/{guid}"
    // name pins that device. The label is kept so a disconnected
    // device can still be shown by name while playback falls back
    // to the system default.
    std::string audioDevice = "auto";
    std::wstring audioDeviceLabel;
    bool loudnorm = true;      // ffmpeg loudnorm for the Chrome audio stream
    int audioDelayMs = 0;      // -2000..2000, positive = audio later
    int eqPreset = 0;          // 0 off, 1 bass, 2 treble, 3 voice, 4 rock
    int channelMix = 0;        // 0 original, 1 mono mix, 2 swap L/R
    // 자막 (내장)
    bool subAutoLoad = true;   // same-name subtitle file auto-load
    int subFontSize = 55;      // mpv sub-font-size
    int subPos = 100;          // mpv sub-pos (100 = bottom)
    int subColor = 0;          // index into kSubColors
    bool subBackOn = false;    // subtitle background box (v2.0.36)
    int subBackColor = 0;      // index into kSubBackColors
    int subBackOpacity = 60;   // background opacity percent 0..100
    int subDelayMs = 0;        // mpv sub-delay
    std::string subTranslateSource = "auto";  // subtitle file translation source ("auto" or lang code)
    std::string subFileFormat = "smi";  // generated/translated subtitle file: "smi" (default, user) / "srt"
    // 음성인식·번역 (크롬)
    bool translateOn = true;
    std::string captionLang = "ko-KR";   // live_caption_language
    std::string translateLang = "ko";    // live_translate_target_language
    // 음성인식 자막 생성 (whisper.cpp 로컬 엔진, stage 5)
    std::string whisperModel = "small";  // kWhisperModels id (default small)
    std::string whisperLang = "auto";    // "auto" or whisper code (ko/en/ja/...)
    std::string whisperDevice = "auto";  // "auto" (GPU if present) / "gpu" / "cpu"
    bool whisperAutoTranslate = false;   // translate generated subs at once
    // 스킨·화면
    std::string theme = "dark";  // kThemes id, saved by name
    std::string iconSet = "lucide";  // kIconSets id, saved by name
    bool barAutoHide = true;   // fullscreen menu bar auto-hide
    bool mouseGesture = true;  // right-drag gestures (v2.0.22)
    // Remappable letter hotkeys (v2.0.23), virtual-key codes A-Z.
    int keyMute = 'M', keyTop = 'T', keyBookmark = 'B';
    int keyFull = 'F', keyOpen = 'O';
    bool alwaysOnTop = false;
    // 기록
    std::wstring lastFile;
    double lastPos = 0;
    double lastDur = 0;
    std::vector<std::wstring> recent;    // newest first, max 20
    std::vector<ResumeEntry> resume;     // newest first, max 20
    std::vector<ResumeEntry> bookmarks;  // newest first, max 30 (dur unused)
};
static Settings g_set;
static std::wstring g_settingsPathOverride;  // selftest only
static bool g_settingsHadCaptionLang = false;  // upgrade adoption check
static std::wstring SettingsPath() {
    return g_settingsPathOverride.empty() ? AppDataDir() + L"\\settings.ini"
                                          : g_settingsPathOverride;
}
static void LoadSettings() {
    HANDLE f = CreateFileW(SettingsPath().c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    std::string s;
    char buf[65536];
    DWORD got = 0;
    while (s.size() < 1024 * 1024 &&
           ReadFile(f, buf, sizeof buf, &got, nullptr) && got > 0)
        s.append(buf, got);
    CloseHandle(f);
    std::map<std::string, std::string> kv;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t eol = s.find('\n', pos);
        std::string line = s.substr(pos, eol == std::string::npos
                                             ? std::string::npos : eol - pos);
        pos = (eol == std::string::npos) ? s.size() : eol + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq != std::string::npos && eq > 0)
            kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    auto getS = [&](const char* k, const std::string& def) {
        auto it = kv.find(k);
        return it == kv.end() ? def : it->second;
    };
    auto getD = [&](const char* k, double def) {
        auto it = kv.find(k);
        return it == kv.end() ? def : strtod(it->second.c_str(), nullptr);
    };
    auto getI = [&](const char* k, int def) { return (int)getD(k, def); };
    auto getB = [&](const char* k, bool def) { return getI(k, def ? 1 : 0) != 0; };
    g_set.volume = std::clamp(getD("volume", 0.8), 0.0, 1.0);
    g_set.muted = getB("muted", false);
    g_set.skipSec = getI("skipSec", 10);
    if (g_set.skipSec != 5 && g_set.skipSec != 10 && g_set.skipSec != 30) g_set.skipSec = 10;
    g_set.captionOn = getB("captionOn", true);
    // legacy soundOutput key deliberately not read (v2.0.30)
    g_set.ccOn = getB("ccOn", true);
    g_set.fileAssoc = getI("fileAssoc", -1);
    g_set.startMode = std::clamp(getI("startMode", 0), 0, 2);
    g_set.recentOn = getB("recentOn", true);
    g_set.updateAuto = getB("updateAuto", true);
    g_set.singleInstance = getB("singleInstance", true);
    g_set.trayMinimize = getB("trayMinimize", false);
    g_set.shuffle = getB("shuffle", false);
    g_set.defaultRate = std::clamp(getD("defaultRate", 1.0), 0.25, 4.0);
    g_set.resumePos = getB("resumePos", true);
    g_set.repeatMode = std::clamp(getI("repeatMode", 0), 0, 2);
    g_set.aspectMode = std::clamp(getI("aspectMode", 0), 0, 3);
    g_set.rotation = getI("rotation", 0);
    if (g_set.rotation != 0 && g_set.rotation != 90 &&
        g_set.rotation != 180 && g_set.rotation != 270) g_set.rotation = 0;
    g_set.brightness = std::clamp(getI("brightness", 0), -100, 100);
    g_set.contrast = std::clamp(getI("contrast", 0), -100, 100);
    g_set.saturation = std::clamp(getI("saturation", 0), -100, 100);
    g_set.gamma = std::clamp(getI("gamma", 0), -100, 100);
    g_set.flipH = getB("flipH", false);
    g_set.flipV = getB("flipV", false);
    g_set.deinterlace = getB("deinterlace", false);
    g_set.toneMapping = std::clamp(getI("toneMapping", 0), 0, 4);
    g_set.audioDevice = getS("audioDevice", "auto");
    if (g_set.audioDevice.empty()) g_set.audioDevice = "auto";
    g_set.audioDeviceLabel = Utf8ToWide(getS("audioDeviceLabel", ""));
    g_set.loudnorm = getB("loudnorm", true);
    g_set.audioDelayMs = std::clamp(getI("audioDelayMs", 0), -2000, 2000);
    g_set.eqPreset = std::clamp(getI("eqPreset", 0), 0, 4);
    g_set.channelMix = std::clamp(getI("channelMix", 0), 0, 2);
    g_set.subAutoLoad = getB("subAutoLoad", true);
    g_set.subFontSize = std::clamp(getI("subFontSize", 55), 20, 100);
    g_set.subPos = std::clamp(getI("subPos", 100), 50, 110);
    g_set.subColor = std::clamp(getI("subColor", 0), 0, 3);
    g_set.subBackOn = getB("subBackOn", false);
    g_set.subBackColor = std::clamp(getI("subBackColor", 0), 0, 3);
    g_set.subBackOpacity = std::clamp(getI("subBackOpacity", 60), 0, 100);
    g_set.subDelayMs = std::clamp(getI("subDelayMs", 0), -kSubDelayLimitMs,
                                  kSubDelayLimitMs);
    g_set.subTranslateSource = getS("subTranslateSource", "auto");
    g_set.subFileFormat = getS("subFileFormat", "smi");
    if (g_set.subFileFormat != "smi" && g_set.subFileFormat != "srt")
        g_set.subFileFormat = "smi";
    g_set.translateOn = getB("translateOn", true);
    g_settingsHadCaptionLang = kv.count("captionLang") > 0;
    g_set.captionLang = getS("captionLang", "ko-KR");
    g_set.translateLang = getS("translateLang", "ko");
    g_set.whisperModel = getS("whisperModel", "small");
    if (g_set.whisperModel != "tiny" && g_set.whisperModel != "base" &&
        g_set.whisperModel != "small" && g_set.whisperModel != "medium" &&
        g_set.whisperModel != "large-v3-turbo-q5_0" &&
        g_set.whisperModel != "large-v3-turbo")
        g_set.whisperModel = "small";
    g_set.whisperLang = getS("whisperLang", "auto");
    g_set.whisperDevice = getS("whisperDevice", "auto");
    if (g_set.whisperDevice != "auto" && g_set.whisperDevice != "gpu" &&
        g_set.whisperDevice != "cpu")
        g_set.whisperDevice = "auto";
    g_set.whisperAutoTranslate = getB("whisperAutoTranslate", false);
    g_set.theme = kThemes[ThemeIndexFromName(getS("theme", "dark"))].id;
    g_themeIndex = ThemeIndexFromName(g_set.theme);  // applied at startup
    g_set.iconSet =
        kIconSets[IconSetIndexFromName(getS("iconSet", "lucide"))].id;
    g_iconSetIndex = IconSetIndexFromName(g_set.iconSet);
    g_set.barAutoHide = getB("barAutoHide", true);
    g_set.mouseGesture = getB("mouseGesture", true);
    auto getKey = [&](const char* k, int def) {
        int v = getI(k, def);
        return (v >= 'A' && v <= 'Z') ? v : def;
    };
    g_set.keyMute = getKey("keyMute", 'M');
    g_set.keyTop = getKey("keyTop", 'T');
    g_set.keyBookmark = getKey("keyBookmark", 'B');
    g_set.keyFull = getKey("keyFull", 'F');
    g_set.keyOpen = getKey("keyOpen", 'O');
    g_set.alwaysOnTop = getB("alwaysOnTop", false);
    g_set.lastFile = Utf8ToWide(getS("lastFile", ""));
    g_set.lastPos = getD("lastPos", 0);
    g_set.lastDur = getD("lastDur", 0);
    g_set.recent.clear();
    for (int i = 1; i <= 20; i++) {
        std::string v = getS(("recent" + std::to_string(i)).c_str(), "");
        if (!v.empty()) g_set.recent.push_back(Utf8ToWide(v));
    }
    g_set.resume.clear();
    for (int i = 1; i <= 20; i++) {
        std::string p = getS(("pos" + std::to_string(i) + "Path").c_str(), "");
        if (p.empty()) continue;
        ResumeEntry e;
        e.path = Utf8ToWide(p);
        e.pos = getD(("pos" + std::to_string(i) + "Time").c_str(), 0);
        e.dur = getD(("pos" + std::to_string(i) + "Dur").c_str(), 0);
        g_set.resume.push_back(e);
    }
    g_set.bookmarks.clear();
    for (int i = 1; i <= 30; i++) {
        std::string p = getS(("bookmark" + std::to_string(i) + "Path").c_str(), "");
        if (p.empty()) continue;
        ResumeEntry e;
        e.path = Utf8ToWide(p);
        e.pos = getD(("bookmark" + std::to_string(i) + "Time").c_str(), 0);
        g_set.bookmarks.push_back(e);
    }
}
static void SaveSettings() {
    SHCreateDirectoryExW(nullptr, AppDataDir().c_str(), nullptr);
    std::string s;
    char b[256];
    auto num = [&](const char* k, double v) {
        snprintf(b, sizeof b, "%s=%.3f\n", k, v);
        s += b;
    };
    auto integer = [&](const char* k, int v) {
        snprintf(b, sizeof b, "%s=%d\n", k, v);
        s += b;
    };
    auto boolean = [&](const char* k, bool v) { integer(k, v ? 1 : 0); };
    num("volume", g_set.volume);
    boolean("muted", g_set.muted);
    integer("skipSec", g_set.skipSec);
    boolean("captionOn", g_set.captionOn);
    boolean("ccOn", g_set.ccOn);
    integer("fileAssoc", g_set.fileAssoc);
    integer("startMode", g_set.startMode);
    boolean("recentOn", g_set.recentOn);
    boolean("updateAuto", g_set.updateAuto);
    boolean("singleInstance", g_set.singleInstance);
    boolean("trayMinimize", g_set.trayMinimize);
    boolean("shuffle", g_set.shuffle);
    num("defaultRate", g_set.defaultRate);
    boolean("resumePos", g_set.resumePos);
    integer("repeatMode", g_set.repeatMode);
    integer("aspectMode", g_set.aspectMode);
    integer("rotation", g_set.rotation);
    integer("brightness", g_set.brightness);
    integer("contrast", g_set.contrast);
    integer("saturation", g_set.saturation);
    integer("gamma", g_set.gamma);
    boolean("flipH", g_set.flipH);
    boolean("flipV", g_set.flipV);
    boolean("deinterlace", g_set.deinterlace);
    integer("toneMapping", g_set.toneMapping);
    s += "audioDevice=" + g_set.audioDevice + "\n";
    s += "audioDeviceLabel=" + WideToUtf8(g_set.audioDeviceLabel) + "\n";
    boolean("loudnorm", g_set.loudnorm);
    integer("audioDelayMs", g_set.audioDelayMs);
    integer("eqPreset", g_set.eqPreset);
    integer("channelMix", g_set.channelMix);
    boolean("subAutoLoad", g_set.subAutoLoad);
    integer("subFontSize", g_set.subFontSize);
    integer("subPos", g_set.subPos);
    integer("subColor", g_set.subColor);
    boolean("subBackOn", g_set.subBackOn);
    integer("subBackColor", g_set.subBackColor);
    integer("subBackOpacity", g_set.subBackOpacity);
    integer("subDelayMs", g_set.subDelayMs);
    s += "subTranslateSource=" + g_set.subTranslateSource + "\n";
    s += "subFileFormat=" + g_set.subFileFormat + "\n";
    boolean("translateOn", g_set.translateOn);
    s += "captionLang=" + g_set.captionLang + "\n";
    s += "translateLang=" + g_set.translateLang + "\n";
    s += "whisperModel=" + g_set.whisperModel + "\n";
    s += "whisperLang=" + g_set.whisperLang + "\n";
    s += "whisperDevice=" + g_set.whisperDevice + "\n";
    boolean("whisperAutoTranslate", g_set.whisperAutoTranslate);
    s += "theme=" + g_set.theme + "\n";
    s += "iconSet=" + g_set.iconSet + "\n";
    boolean("barAutoHide", g_set.barAutoHide);
    boolean("mouseGesture", g_set.mouseGesture);
    integer("keyMute", g_set.keyMute);
    integer("keyTop", g_set.keyTop);
    integer("keyBookmark", g_set.keyBookmark);
    integer("keyFull", g_set.keyFull);
    integer("keyOpen", g_set.keyOpen);
    boolean("alwaysOnTop", g_set.alwaysOnTop);
    s += "lastFile=" + WideToUtf8(g_set.lastFile) + "\n";
    num("lastPos", g_set.lastPos);
    num("lastDur", g_set.lastDur);
    for (size_t i = 0; i < g_set.recent.size() && i < 20; i++)
        s += "recent" + std::to_string(i + 1) + "=" + WideToUtf8(g_set.recent[i]) + "\n";
    for (size_t i = 0; i < g_set.resume.size() && i < 20; i++) {
        std::string p = "pos" + std::to_string(i + 1);
        s += p + "Path=" + WideToUtf8(g_set.resume[i].path) + "\n";
        num((p + "Time").c_str(), g_set.resume[i].pos);
        num((p + "Dur").c_str(), g_set.resume[i].dur);
    }
    for (size_t i = 0; i < g_set.bookmarks.size() && i < 30; i++) {
        std::string p = "bookmark" + std::to_string(i + 1);
        s += p + "Path=" + WideToUtf8(g_set.bookmarks[i].path) + "\n";
        num((p + "Time").c_str(), g_set.bookmarks[i].pos);
    }
    HANDLE f = CreateFileW(SettingsPath().c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(f, s.data(), (DWORD)s.size(), &w, nullptr);
        CloseHandle(f);
    }
}

// Caption/translate language choices. captionCode is Chrome's
// live_caption_language value, targetCode live_translate_target_language.
struct LangOption {
    const wchar_t* label;
    const char* captionCode;
    const char* targetCode;
};
static const LangOption kLangOptions[] = {
    {L"한국어", "ko-KR", "ko"},
    {L"영어", "en-US", "en"},
    {L"일본어", "ja-JP", "ja"},
    {L"중국어 (간체)", "zh-CN", "zh-CN"},
    {L"스페인어", "es-ES", "es"},
    {L"프랑스어", "fr-FR", "fr"},
    {L"독일어", "de-DE", "de"},
    {L"이탈리아어", "it-IT", "it"},
    {L"포르투갈어", "pt-BR", "pt"},
};
static const int kLangCount = (int)(sizeof(kLangOptions) / sizeof(kLangOptions[0]));
struct SubColorOption {
    const wchar_t* label;
    const char* hex;  // mpv sub-color
};
static const SubColorOption kSubColors[] = {
    {L"흰색", "#FFFFFF"},
    {L"노란색", "#FFFF00"},
    {L"하늘색", "#7FD4FF"},
    {L"초록색", "#7DFF8A"},
};
// Subtitle background box colors (v2.0.36, user request). mpv takes
// sub-border-style=background-box plus sub-back-color as #AARRGGBB;
// the alpha byte comes from the opacity setting.
struct SubBackColorOption {
    const wchar_t* label;
    const char* rgb;  // RRGGBB
};
static const SubBackColorOption kSubBackColors[] = {
    {L"검정", "000000"},
    {L"흰색", "FFFFFF"},
    {L"회색", "333333"},
    {L"파랑", "0B3D91"},
};
static const int kSubBackColorCount =
    (int)(sizeof(kSubBackColors) / sizeof(kSubBackColors[0]));
static std::string SubBackColorValue(int colorIdx, int opacityPct) {
    int idx = std::clamp(colorIdx, 0, kSubBackColorCount - 1);
    int alpha = (int)std::lround(
        std::clamp(opacityPct, 0, 100) * 255.0 / 100.0);
    char b[16];
    snprintf(b, sizeof b, "#%02X%s", alpha, kSubBackColors[idx].rgb);
    return b;
}

// File types offered in the association tabs (also used to detect
// audio-only playback for the music display).
static const wchar_t* kVideoExts[] = {
    L".mp4", L".mkv", L".avi", L".mov", L".wmv", L".flv", L".webm",
    L".ts", L".m2ts", L".mts", L".mpg", L".mpeg", L".m4v", L".3gp",
    L".rmvb", L".vob", L".asf", L".ogv"};
static const wchar_t* kAudioExts[] = {
    L".mp3", L".flac", L".wav", L".ogg", L".m4a", L".aac", L".wma",
    L".opus", L".mka", L".ape"};
static const int kVideoExtCount = (int)(sizeof(kVideoExts) / sizeof(kVideoExts[0]));
static const int kAudioExtCount = (int)(sizeof(kAudioExts) / sizeof(kAudioExts[0]));
static std::wstring FileExtLower(const std::wstring& path) {
    std::wstring b = BaseName(path);
    size_t p = b.find_last_of(L'.');
    return p == std::wstring::npos ? L"" : LowerW(b.substr(p));
}
static bool IsAudioFile(const std::wstring& path) {
    std::wstring e = FileExtLower(path);
    for (auto a : kAudioExts) if (e == a) return true;
    return false;
}
static bool IsMediaFile(const std::wstring& path) {
    std::wstring e = FileExtLower(path);
    for (auto a : kVideoExts) if (e == a) return true;
    for (auto a : kAudioExts) if (e == a) return true;
    return false;
}
// Network stream URL (URL 열기, v2.0.20). mpv and the ffmpeg audio
// feed both accept these directly as the input path.
static bool IsUrlPath(const std::wstring& path) {
    return path.rfind(L"http://", 0) == 0 ||
           path.rfind(L"https://", 0) == 0 ||
           path.rfind(L"rtsp://", 0) == 0 ||
           path.rfind(L"rtmp://", 0) == 0;
}
// Media files directly inside a folder (not recursive), natural name
// order (ep2 before ep10) for 폴더 열기 -> playlist.
static std::vector<std::wstring> CollectFolderMedia(const std::wstring& folder) {
    std::vector<std::wstring> out;
    std::wstring pattern = folder + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = fd.cFileName;
        if (IsMediaFile(name)) out.push_back(folder + L"\\" + name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end(),
              [](const std::wstring& a, const std::wstring& b) {
                  return StrCmpLogicalW(BaseName(a).c_str(),
                                        BaseName(b).c_str()) < 0;
              });
    return out;
}
// Folder media including subfolders (폴더 열기 하위 포함), capped so a
// whole drive does not hang the UI; natural order by full path.
static std::vector<std::wstring> CollectFolderMediaRecursive(
    const std::wstring& folder, size_t cap = 1000) {
    std::vector<std::wstring> out;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(
             folder, std::filesystem::directory_options::skip_permission_denied,
             ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        if (out.size() >= cap) break;
        if (it->is_regular_file(ec) && IsMediaFile(it->path().wstring()))
            out.push_back(it->path().wstring());
    }
    std::sort(out.begin(), out.end(),
              [](const std::wstring& a, const std::wstring& b) {
                  int c = StrCmpLogicalW(BaseName(a).c_str(),
                                         BaseName(b).c_str());
                  return c != 0 ? c < 0 : a < b;
              });
    return out;
}
// Shuffle next index: random other file (repeat-one still wins).
static int NextIndexShuffle(int index, int count, int repeatMode,
                            int randVal) {
    if (count <= 0 || index < 0) return -1;
    if (repeatMode == 1) return index;
    if (count == 1) return repeatMode == 2 ? index : -1;
    int n = ((randVal % (count - 1)) + (count - 1)) % (count - 1);
    if (n >= index) n++;
    return n;
}
// Next playlist index at end of file; -1 = stop.
static int NextIndexOnEof(int index, int count, int repeatMode) {
    if (count <= 0 || index < 0) return -1;
    if (repeatMode == 1) return index;                 // one file
    if (index + 1 < count) return index + 1;           // advance
    if (repeatMode == 2) return 0;                     // all: wrap
    return -1;
}
// Fine rate adjustment ([ / ] keys): 0.25..4.0 in 0.1 steps.
static double ClampRate(double r) {
    r = std::clamp(r, 0.25, 4.0);
    return std::round(r * 100.0) / 100.0;
}
struct Chapter {
    double time = 0;
    std::wstring title;
};
// Index of the chapter containing pos (-1 = before the first / none).
static int ChapterIndexAt(const std::vector<Chapter>& chs, double pos) {
    int idx = -1;
    for (size_t i = 0; i < chs.size(); i++)
        if (pos + 0.001 >= chs[i].time) idx = (int)i;
    return idx;
}
static void AddRecentFile(const std::wstring& path) {
    if (!g_set.recentOn || path.empty()) return;
    auto& r = g_set.recent;
    r.erase(std::remove(r.begin(), r.end(), path), r.end());
    r.insert(r.begin(), path);
    if (r.size() > 20) r.resize(20);
}
static double SavedResumePos(const std::wstring& path) {
    for (auto& e : g_set.resume) {
        if (e.path == path) {
            // Only resume mid-file: near the start/end it is noise
            // (and past-the-end would make ffmpeg return nothing).
            if (e.pos > 10 && e.dur > 0 && e.pos < e.dur - 10) return e.pos;
            return 0;
        }
    }
    return 0;
}
static void StoreResumePos(const std::wstring& path, double pos, double dur) {
    if (path.empty() || pos <= 0) return;
    auto& v = g_set.resume;
    v.erase(std::remove_if(v.begin(), v.end(),
                           [&](const ResumeEntry& e) { return e.path == path; }),
            v.end());
    v.insert(v.begin(), ResumeEntry{path, pos, dur});
    if (v.size() > 20) v.resize(20);
}
static void ClearResumePos(const std::wstring& path) {
    auto& v = g_set.resume;
    v.erase(std::remove_if(v.begin(), v.end(),
                           [&](const ResumeEntry& e) { return e.path == path; }),
            v.end());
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
    std::string externalFilename;  // mpv external-filename (external subs)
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
// A-B 구간 반복 (v2.0.14): -1 = unset. Enforced in SyncTick by seeking
// both mpv and the Chrome audio back to A, so captions stay in sync
// (mpv's own ab-loop would loop only the video side).
static double g_abA = -1, g_abB = -1;
static double g_pendingStartPos = -1;  // bookmark jump into another file
// Intended playback start position while the Chrome handshake is
// pending. If Chrome was launched lazily and its audio page connects
// after SendLoadCmd was broadcast, the /events handler loads the
// stream at this position instead of mpv's not-yet-seeked position.
static std::atomic<double> g_pendingChromeStartPos{-1};
static long long g_pendingChromeSyncMs = 0;  // sub-seek chrome resync due

// Sound always comes from the player (native mpv); there is no
// sound-output option anymore (v2.0.30, user: the caption-minimum
// volume was verified in v2.0.24, so Chrome never needs to be the
// audible output). Chrome is never muted (muted media gets no live
// captions, user 2026-12-21): while captions are on it keeps playing
// at this caption-minimum volume, 0.001 = -60dB, inaudible under the
// native sound, while the caption engine still hears the stream
// (measured 2026-12-21, see GEMINI.md). User volume/mute only affect
// the native sound, never this feed.
static const double kChromeCaptionVolume = 0.001;
static bool ChromeMuted() { return false; }
static double ChromeAudioVolume() {
    return g_set.captionOn ? kChromeCaptionVolume : 0.0;
}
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
  else if (c.cmd === 'reload') { location.reload(); }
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

// Equalizer / channel-mix filters (v2.0.15). The same ffmpeg filter
// syntax is used for the Chrome caption stream (-af) and for native
// playback (mpv af=lavfi=[...]), so captions hear what the user hears.
static std::string EqFilter(int preset) {
    auto band = [](int f, int g) {
        return "equalizer=f=" + std::to_string(f) +
               ":width_type=o:width=2:g=" + std::to_string(g);
    };
    switch (preset) {
    case 1: return band(60, 8) + "," + band(150, 5);            // 저음 강조
    case 2: return band(6000, 6) + "," + band(12000, 8);        // 고음 강조
    case 3: return band(300, -3) + "," + band(3000, 6) + "," +
                   band(6000, 4);                                // 음성 선명
    case 4: return band(60, 6) + "," + band(400, -3) + "," +
                   band(6000, 5);                                // 록
    default: return "";
    }
}
static std::string ChannelFilter(int mix) {
    if (mix == 1) return "pan=mono|c0=0.5*c0+0.5*c1";
    if (mix == 2) return "pan=stereo|c0=c1|c1=c0";
    return "";
}
static std::string AudioFilterChain(bool includeLoudnorm) {
    std::string chain;
    auto add = [&](const std::string& f) {
        if (f.empty()) return;
        if (!chain.empty()) chain += ",";
        chain += f;
    };
    add(EqFilter(g_set.eqPreset));
    add(ChannelFilter(g_set.channelMix));
    if (includeLoudnorm && g_set.loudnorm)
        add("loudnorm=I=-16:TP=-1.5:LRA=11");
    return chain;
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
    // loudnorm can be turned off in settings (소리 tab); quiet sources
    // then may not be recognized by Live Caption at all (see above).
    // EQ/channel-mix ride the same chain so Chrome sound matches native.
    std::string chain = AudioFilterChain(true);
    if (!chain.empty()) cmd += L" -af " + Utf8ToWide(chain);
    cmd += (g_set.channelMix == 1 ? L" -ac 1" : L" -ac 2");
    cmd += L" -ar 48000 -c:a libmp3lame -b:a 192k -f mp3 -";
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
#define WM_APP_SUBTRANSLATE (WM_APP + 8)  // subtitle translation progress/done
#define WM_APP_WHISPER (WM_APP + 9)       // whisper generation progress/done
#define WM_APP_BATCH (WM_APP + 10)        // batch subtitle translation progress/done
#define WM_APP_CLIP_DONE (WM_APP + 12)    // A-B clip save done (note string)
#define WM_APP_RESTORE_OVERLAY_HIDE (WM_APP + 13)  // v2.0.33 restore overlay

// ---- modeless progress windows (v2.0.18) ----
// BUG (user 2026-12-21 "추출중에 다른거 조작이 안되면 안되지", still
// broken in v2.0.17): v2.0.17 only stopped disabling the owner. The
// progress dialog still ran a nested modal-style loop on the UI
// thread, stole keyboard focus to its cancel button (space/Esc then
// CANCELLED the job, arrows/space never reached playback), was an
// owned popup with no minimize box glued above the player, treated
// X as cancel, and ended with a modal MessageBox. Worse, starting
// extraction from the settings dialog left the main window DISABLED
// for the whole job (settings disabled it, whisper nested inside).
// Measured with a session-0 harness replicating the pattern: mouse
// clicks/timers got through, but space+Esc produced 2 cancel
// commands and no playback keys until focus returned to main.
// Fix: extraction/download/translation run entirely in workers and
// their progress windows are true modeless top-level windows shown
// without activation (focus stays where the user was), minimizable,
// X/숨기기 hides without cancelling, the 자막 menu (or pressing the
// start button again) reopens them, and completion is reported in
// the window itself instead of a modal box. Settings is modeless
// too and never disables the main window.
#define ID_PROGRESS_HIDE 6001
#define ID_PROGRESS_TRANSLATE 6002
// Conversion-window rerun controls (v2.0.25): pick other files /
// change options and run again without closing the window.
#define ID_WHISPER_PICK 6010
#define ID_WHISPER_PLAYING 6011
#define ID_WHISPER_START 6012
#define ID_WHISPER_MODEL 6013
#define ID_WHISPER_LANG 6014
#define ID_WHISPER_DEVICE 6015
#define ID_WHISPER_FORMAT 6016
#define ID_WHISPER_AUTOTR 6017
#define ID_WHISPER_CLEARLOG 6018
static HWND g_progressWnd = nullptr;  // whisper/translate/batch window
static bool g_closeAfterJobs = false;  // main close waits for cancel
static bool AnyJobRunning();           // defined after the job UIs
static void CancelAllJobs();
static void ShowModelessWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    // SW_RESTORE alone does not un-hide a SW_HIDE window (measured
    // in selftest); restore only when minimized, else plain show.
    ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(hwnd);
}
static void ShowProgressWindow() { ShowModelessWindow(g_progressWnd); }
static void MaybeCloseAfterJobs() {
    if (g_closeAfterJobs && !AnyJobRunning() && g_main)
        PostMessageW(g_main, WM_CLOSE, 0, 0);
}

// Bubble window state for /state diagnostics (defined with the
// bubble hide/show code below).
static void BubbleStateForReport(int& count, int& alpha, long long& ex);
static bool ChromeRunning();  // defined in the Chrome section below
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
    } else if (route == "/translate-page") {
        // Minimal page hosting Chrome's Translator/LanguageDetector APIs
        // for subtitle file translation when no audio page exists yet.
        // No audio element: creating a second audio page would double-play.
        reply("<!DOCTYPE html><html lang=\"ko\"><head><meta charset=\"utf-8\">"
              "<title>EasyPlayer 자막 번역</title></head><body>"
              "자막 번역용 페이지입니다.</body></html>",
              "text/html; charset=utf-8");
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
            double base = g_pendingStart && g_pendingChromeStartPos.load() >= 0
                              ? g_pendingChromeStartPos.load()
                              : g_mpv.GetDouble("time-pos", 0);
            double pos = std::max(0.0, base -
                                           g_set.audioDelayMs / 1000.0);
            bool paused = g_mpv.GetFlag("pause", false) && !g_pendingStart;
            char j[256];
            snprintf(j, sizeof j, "{\"cmd\":\"load\",\"pos\":%.3f,\"playing\":%s,\"volume\":%.3f,\"muted\":%s,\"rate\":%.3f}",
                     pos, paused ? "false" : "true", ChromeAudioVolume(),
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
        int bubbleCount = 0, bubbleAlpha = -1;
        long long bubbleEx = 0;
        BubbleStateForReport(bubbleCount, bubbleAlpha, bubbleEx);
        {
            std::lock_guard<std::mutex> lk(g_st.mu);
            char b[1024];
            snprintf(b, sizeof b,
                     "{\"hasFile\":%s,\"chromeConnected\":%s,\"chromePos\":%.3f,\"chromePaused\":%s,"
                     "\"chromeMuted\":%s,\"chromeVolume\":%.4f,\"volume\":%.3f,\"corrections\":%d,\"mpvPos\":%.3f,\"mpvPaused\":%s,"
                     "\"captionOn\":%s,\"mpvMuted\":%s,\"chromeRunning\":%s,"
                     "\"bubbleCount\":%d,\"bubbleAlpha\":%d,\"bubbleEx\":%lld,"
                     "\"playlist\":%zu,\"playIndex\":%d,\"version\":\"%s\",\"chromeVis\":\"%s\"}",
                     g_st.hasFile ? "true" : "false", g_st.chromeConnected ? "true" : "false",
                     g_st.chromePos, g_st.chromePaused ? "true" : "false",
                     ChromeMuted() ? "true" : "false", ChromeAudioVolume(),
                     g_set.volume, g_st.corrections,
                     g_mpv.GetDouble("time-pos", 0), g_mpv.GetFlag("pause", false) ? "true" : "false",
                     g_set.captionOn ? "true" : "false",
                     g_mpv.GetFlag("mute", false) ? "true" : "false",
                     ChromeRunning() ? "true" : "false",
                     bubbleCount, bubbleAlpha, bubbleEx,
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
// With single-instance off, a second player gets its own Chrome profile
// (two players sharing one profile would fight over the audio window and
// the ghost attributes). The first/only player keeps the original profile
// with the user's caption settings and language packs.
static bool g_multiInstance = false;
static std::wstring ChromeProfileDir() {
    if (g_multiInstance)
        return AppDataDir() + L"\\ChromeProfile-" +
               std::to_wstring(GetCurrentProcessId());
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
    std::string json =
        "{\"accessibility\":{\"captions\":{"
        // Pref always seeded on: the toggle only hides/shows the
        // caption bubble window, never the engine (see toggle section).
        "\"live_caption_enabled\":true"
        ",\"live_caption_language\":\"" + g_set.captionLang + "\""
        ",\"live_translate_enabled\":" + std::string(g_set.translateOn ? "true" : "false") +
        ",\"live_translate_target_language\":\"" + g_set.translateLang + "\""
        "}}}";
    HANDLE f = CreateFileW(pref.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(f, json.data(), (DWORD)json.size(), &w, nullptr);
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
// True once this process has launched the dedicated Chrome and has not
// closed it since. Chrome is launched lazily (v2.0.30): only while
// captions are on, or when the user explicitly opens the caption
// settings page. With captions saved off, startup and playback never
// start Chrome at all.
static std::atomic<bool> g_chromeLaunched{false};
// Serializes launch / shutdown / startup cleanup so two callers (toggle
// on the UI thread, caption-settings thread, pref-apply thread) can
// never launch two Chromes for the same profile at once.
static std::mutex g_chromeMu;
static void CaptionToggleLog(const std::string& line);  // defined below
static bool IsCaptionBubbleTitle(const wchar_t* title);
static bool IsCaptionBubbleWindow(HWND hwnd, HWND ghost, DWORD browserPid);
static bool ProcessAlive(DWORD pid) {
    if (!pid) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD code = 0;
    bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
}

// ---- dedicated Chrome identification by profile path (v2.0.38) ----
// User report 2026-12-22: pressing the translate toggle showed a Chrome
// window, and the window stayed after the player exited. Measured root
// cause: a dedicated Chrome left over from an abnormal exit (or any
// second launch while the profile was already running) makes the new
// chrome.exe a forwarding stub that exits immediately, while the real
// browser opens a NEW app window (0,0 136x80, alpha 255) that was never
// ghosted -- FindChromeWindow kept returning the old ghost window, and
// ChromeRunning() checked the dead stub pid, so every toggle-on
// launched yet another visible duplicate. Exit posted WM_CLOSE to one
// window only, so the duplicates (and the browser) stayed. Fix: the
// dedicated Chrome is identified by its --user-data-dir profile path
// (never by title alone, never the user's own Chrome), duplicates are
// never launched, every audio window is ghosted, exit shuts the whole
// dedicated browser down and verifies it, and a leftover is cleaned up
// on the next start. A kill-on-close job object also ties the Chrome
// lifetime to the player so an abnormal exit cannot leave it behind.
static std::wstring NormalizePathForCompare(std::wstring p) {
    for (auto& c : p) {
        if (c == L'/') c = L'\\';
        c = (wchar_t)towlower(c);
    }
    while (p.size() > 3 && p.back() == L'\\') p.pop_back();
    return p;
}
// Extract the --user-data-dir value from a Chrome command line (quoted
// for the browser process, unquoted for crashpad-handler). "" if absent.
static std::wstring ParseUserDataDir(const std::wstring& cmd) {
    std::wstring low = cmd;
    for (auto& c : low) c = (wchar_t)towlower(c);
    const std::wstring key = L"--user-data-dir=";
    size_t pos = low.find(key);
    if (pos == std::wstring::npos) return L"";
    size_t begin = pos + key.size();
    if (begin < cmd.size() && cmd[begin] == L'"') {
        size_t end = cmd.find(L'"', begin + 1);
        if (end == std::wstring::npos) return L"";
        return cmd.substr(begin + 1, end - begin - 1);
    }
    size_t end = cmd.find(L' ', begin);
    return cmd.substr(begin, end == std::wstring::npos
                                 ? std::wstring::npos : end - begin);
}
static bool CommandLineMatchesProfile(const std::wstring& cmd,
                                      const std::wstring& profile) {
    std::wstring dir = ParseUserDataDir(cmd);
    return !dir.empty() &&
           NormalizePathForCompare(dir) == NormalizePathForCompare(profile);
}
// Browser process = profile match without a --type= child switch
// (renderer/gpu/utility/crashpad children are not browsers).
static bool IsDedicatedBrowserCmdline(const std::wstring& cmd,
                                     const std::wstring& profile) {
    std::wstring low = cmd;
    for (auto& c : low) c = (wchar_t)towlower(c);
    return low.find(L" --type=") == std::wstring::npos &&
           CommandLineMatchesProfile(cmd, profile);
}
// True for <AppData>\EasyPlayer\ChromeProfile and ...\ChromeProfile-<pid>
// (the caption profiles). The translate profile and the user's own
// Chrome profile deliberately do not match.
static bool IsCaptionProfilePath(const std::wstring& dir) {
    std::wstring n = NormalizePathForCompare(dir);
    std::wstring base = NormalizePathForCompare(AppDataDir()) +
                        L"\\chromeprofile";
    if (n == base) return true;
    if (n.rfind(base + L"-", 0) != 0) return false;
    std::wstring suffix = n.substr(base.size() + 1);
    return !suffix.empty() &&
           suffix.find_first_not_of(L"0123456789") == std::wstring::npos;
}
static std::wstring ProcessCommandLine(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION |
                               PROCESS_VM_READ,
                           FALSE, pid);
    if (!h) h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    struct UnicodeString {
        USHORT Length;
        USHORT MaximumLength;
        PWSTR Buffer;
    };
    using NtQueryFn = LONG(WINAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static NtQueryFn ntQuery = []() -> NtQueryFn {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll ? (NtQueryFn)GetProcAddress(
                           ntdll, "NtQueryInformationProcess")
                     : nullptr;
    }();
    std::wstring out;
    if (ntQuery) {
        // ProcessCommandLineInformation = 60 (Windows 8.1+).
        ULONG need = 0;
        ntQuery(h, 60, nullptr, 0, &need);
        if (need > 0 && need < 1024 * 1024) {
            std::vector<char> buf(need);
            if (ntQuery(h, 60, buf.data(), need, &need) >= 0) {
                auto* us = (UnicodeString*)buf.data();
                if (us->Buffer && us->Length > 0)
                    out.assign(us->Buffer, us->Length / sizeof(wchar_t));
            }
        }
    }
    CloseHandle(h);
    return out;
}
struct DedicatedBrowser {
    DWORD pid;
    std::wstring profile;  // as written on the command line
};
// All Chrome browser processes whose --user-data-dir is a caption
// profile. The user's own Chrome (different profile) never appears.
static std::vector<DedicatedBrowser> FindCaptionProfileBrowsers() {
    std::vector<DedicatedBrowser> out;
    if (g_selfTest) return out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"chrome.exe") != 0) continue;
            std::wstring cmd = ProcessCommandLine(pe.th32ProcessID);
            if (cmd.empty()) continue;
            std::wstring low = cmd;
            for (auto& c : low) c = (wchar_t)towlower(c);
            if (low.find(L" --type=") != std::wstring::npos) continue;
            std::wstring dir = ParseUserDataDir(cmd);
            if (IsCaptionProfilePath(dir))
                out.push_back({pe.th32ProcessID, dir});
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}
static std::vector<DWORD> FindDedicatedBrowserPids(
    const std::wstring& profile) {
    std::vector<DWORD> out;
    for (auto& b : FindCaptionProfileBrowsers())
        if (NormalizePathForCompare(b.profile) ==
            NormalizePathForCompare(profile))
            out.push_back(b.pid);
    return out;
}
// Kill-on-close job: when the player process dies for any reason
// (crash, Task Manager kill, installer), the OS closes the job handle
// and terminates the dedicated Chrome with it. The handle is kept open
// for the whole player lifetime on purpose.
static void AssignChromeToJob(HANDLE process) {
    static HANDLE job = []() -> HANDLE {
        HANDLE j = CreateJobObjectW(nullptr, nullptr);
        if (j) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
            info.BasicLimitInformation.LimitFlags =
                JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(j, JobObjectExtendedLimitInformation,
                                    &info, sizeof(info));
        }
        return j;
    }();
    if (job && !AssignProcessToJobObject(job, process))
        CaptionToggleLog("chrome job assign failed err=" +
                         std::to_string(GetLastError()));
}
// Terminate a profile-identified browser and everything under it
// (descendants by parent chain + any process naming the profile).
// Only ever called after a graceful close timed out.
static void ForceKillChromeProfile(const std::wstring& profile,
                                   const std::vector<DWORD>& browsers) {
    std::map<DWORD, DWORD> parent;
    std::vector<DWORD> targets = browsers;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                parent[pe.th32ProcessID] = pe.th32ParentProcessID;
                if (_wcsicmp(pe.szExeFile, L"chrome.exe") == 0 &&
                    CommandLineMatchesProfile(
                        ProcessCommandLine(pe.th32ProcessID), profile))
                    targets.push_back(pe.th32ProcessID);
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    // Descendants of the browser processes (renderer/gpu/utility have
    // no --user-data-dir on their command lines).
    for (bool grew = true; grew;) {
        grew = false;
        for (auto& kv : parent) {
            if (std::find(targets.begin(), targets.end(), kv.first) !=
                targets.end())
                continue;
            if (std::find(targets.begin(), targets.end(), kv.second) !=
                targets.end()) {
                targets.push_back(kv.first);
                grew = true;
            }
        }
    }
    for (DWORD pid : targets) {
        if (pid == GetCurrentProcessId()) continue;
        HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
        if (h) {
            TerminateProcess(h, 0);
            CloseHandle(h);
        }
    }
}
// Shut down every browser using `profile`: WM_CLOSE to all of its
// windows first (graceful, profile state saved), wait, then force-kill
// the tree if it is still alive. Returns true when none remain.
// Caller holds g_chromeMu (or is startup before any launch).
static bool ShutdownChromeProfileLocked(const std::wstring& profile,
                                        const char* reason) {
    std::vector<DWORD> browsers = FindDedicatedBrowserPids(profile);
    // Our own launched pid is profile-identified by construction even
    // if its command line cannot be read back.
    DWORD own = g_chromePid.load();
    if (NormalizePathForCompare(profile) ==
            NormalizePathForCompare(ChromeProfileDir()) &&
        g_chromeLaunched && ProcessAlive(own) &&
        std::find(browsers.begin(), browsers.end(), own) == browsers.end())
        browsers.push_back(own);
    if (browsers.empty()) return true;
    struct Ctx {
        const std::vector<DWORD>* pids;
    } ctx{&browsers};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = (Ctx*)lp;
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (std::find(c->pids->begin(), c->pids->end(), pid) !=
                c->pids->end())
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return TRUE;
        },
        (LPARAM)&ctx);
    auto anyAlive = [&]() {
        for (DWORD pid : browsers)
            if (ProcessAlive(pid)) return true;
        return false;
    };
    for (int i = 0; i < 40 && anyAlive(); i++) Sleep(50);  // up to 2s
    bool forced = false;
    if (anyAlive()) {
        forced = true;
        ForceKillChromeProfile(profile, browsers);
        for (int i = 0; i < 30 && anyAlive(); i++) Sleep(50);
    }
    // A just-exited browser can linger in the process snapshot while
    // handles drain; "gone" means no ALIVE dedicated browser remains.
    bool gone = false;
    for (int i = 0; i < 20 && !gone; i++) {
        gone = true;
        for (DWORD pid : FindDedicatedBrowserPids(profile))
            if (ProcessAlive(pid)) gone = false;
        if (!gone) Sleep(50);
    }
    char b[192];
    snprintf(b, sizeof b,
             "chrome shutdown (%s): browsers=%zu forced=%d gone=%d",
             reason, browsers.size(), forced ? 1 : 0, gone ? 1 : 0);
    CaptionToggleLog(b);
    return gone;
}
// Exit path: the dedicated Chrome must not outlive the player.
static void ShutdownDedicatedChrome(const char* reason) {
    if (g_selfTest) return;
    std::lock_guard<std::mutex> lk(g_chromeMu);
    ShutdownChromeProfileLocked(ChromeProfileDir(), reason);
    g_chromeLaunched = false;
    g_chromePid = 0;
    g_chromeHwnd = nullptr;
    std::lock_guard<std::mutex> lk2(g_st.mu);
    g_st.chromeConnected = false;
}
static bool IsEasyPlayerProcess(DWORD pid) {
    if (!ProcessAlive(pid)) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    bool ok = QueryFullProcessImageNameW(h, 0, path, &n) != FALSE;
    CloseHandle(h);
    if (!ok) return false;
    std::wstring p = path;
    size_t slash = p.find_last_of(L"\\/");
    std::wstring name =
        slash == std::wstring::npos ? p : p.substr(slash + 1);
    return _wcsicmp(name.c_str(), L"EasyPlayer.exe") == 0;
}
// Startup: clean up a dedicated Chrome left by an abnormal exit of a
// previous player (pre-v2.0.38 builds had no job object, and exit only
// closed one window). Only caption profiles are touched: our own
// profile always (we have not launched anything yet), per-instance
// profiles whose owning player is gone, and the shared profile when
// no other player is running. Another running player's Chrome and the
// user's own Chrome are never touched.
static void CleanupLeftoverChrome(bool otherPlayerRunning) {
    if (g_selfTest) return;
    auto browsers = FindCaptionProfileBrowsers();
    if (browsers.empty()) return;
    std::lock_guard<std::mutex> lk(g_chromeMu);
    std::vector<std::wstring> killProfiles;
    std::wstring own = NormalizePathForCompare(ChromeProfileDir());
    std::wstring shared =
        NormalizePathForCompare(AppDataDir()) + L"\\chromeprofile";
    for (auto& b : browsers) {
        std::wstring n = NormalizePathForCompare(b.profile);
        bool kill = n == own || (!otherPlayerRunning && n == shared);
        if (!kill && n.rfind(shared + L"-", 0) == 0) {
            DWORD owner = (DWORD)_wtoi64(n.c_str() + shared.size() + 1);
            kill = owner != GetCurrentProcessId() &&
                   !IsEasyPlayerProcess(owner);
        }
        if (kill &&
            std::find(killProfiles.begin(), killProfiles.end(), b.profile) ==
                killProfiles.end())
            killProfiles.push_back(b.profile);
    }
    for (auto& profile : killProfiles) {
        CaptionToggleLog("leftover dedicated chrome cleanup: " +
                         WideToUtf8(profile));
        ShutdownChromeProfileLocked(profile, "startup-cleanup");
    }
}
static bool ChromeRunning() {
    DWORD pid = g_chromePid.load();
    if (g_chromeLaunched && ProcessAlive(pid)) return true;
    if (g_selfTest) return false;
    // The launched pid may be a dead forwarding stub while the real
    // dedicated browser (same profile) is alive: adopt it instead of
    // launching another duplicate window into it.
    auto browsers = FindDedicatedBrowserPids(ChromeProfileDir());
    if (browsers.empty()) return false;
    g_chromePid = browsers[0];
    g_chromeHwnd = nullptr;
    g_chromeLaunched = true;
    return true;
}
// Pure launch decision, unit-checked in selftest.
static bool ShouldLaunchChromeForCaptions(bool captionOn, bool chromeRunning) {
    return captionOn && !chromeRunning;
}

static void ApplyChromeWindowModeSoon();
static bool LaunchChrome(std::wstring& err) {
    std::lock_guard<std::mutex> lk(g_chromeMu);
    // Never launch into an already-running dedicated profile: the new
    // process forwards and exits, and the browser opens a visible
    // duplicate window nobody ghosts (the v2.0.38 user report).
    auto existing = FindDedicatedBrowserPids(ChromeProfileDir());
    if (!existing.empty()) {
        DWORD pid = g_chromePid.load();
        if (g_chromeLaunched && ProcessAlive(pid) &&
            std::find(existing.begin(), existing.end(), pid) !=
                existing.end())
            return true;  // already ours
        // Leftover/duplicate browser not launched by us: its audio page
        // points at a dead server/token, so replace it with a fresh
        // ghost launch instead of adopting stale windows.
        ShutdownChromeProfileLocked(ChromeProfileDir(), "relaunch");
        existing = FindDedicatedBrowserPids(ChromeProfileDir());
        if (!existing.empty()) {
            // Could not kill it: adopt + ghost everything rather than
            // opening another visible window.
            g_chromePid = existing[0];
            g_chromeHwnd = nullptr;
            g_chromeLaunched = true;
            CaptionToggleLog("chrome adopt existing (shutdown failed)");
            ApplyChromeWindowModeSoon();
            return true;
        }
    }
    std::wstring chrome = FindChrome();
    if (chrome.empty()) { err = L"Google Chrome을 찾을 수 없음"; return false; }
    SeedChromeProfile();
    char url[256];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/audio-page?token=%s",
             g_port, g_token.c_str());
    // When the window will be ghost-hidden, create it tiny at the corner
    // so nothing visible flashes before the ghost attributes land; it is
    // resized to normal size (still alpha 0) right after. It must still
    // be created on-screen or Chrome keeps the page "hidden" forever.
    // The audio window is ALWAYS ghost, even when this launch is for
    // the caption settings page: only the settings window/tab itself
    // is shown normal (measured 2026-12-22: /json/new opens it as a
    // separate window next to the audio window, and un-ghosting the
    // audio window showed both).
    std::wstring cmd = L"\"" + chrome + L"\" --app=" + Utf8ToWide(url) +
        L" --user-data-dir=\"" + ChromeProfileDir() + L"\"" +
        L" --remote-debugging-port=0"
        L" --autoplay-policy=no-user-gesture-required"
        L" --no-first-run --no-default-browser-check"
        L" --window-size=1,1 --window-position=0,0";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        err = L"Chrome 실행 실패";
        return false;
    }
    AssignChromeToJob(pi.hProcess);
    g_chromePid = pi.dwProcessId;
    g_chromeHwnd = nullptr;
    g_chromeLaunched = true;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    ApplyChromeWindowModeSoon();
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
    if (cached && IsWindow(cached) && IsChromeWidget(cached)) {
        wchar_t title[256] = {};
        GetWindowTextW(cached, title, 256);
        DWORD owner = 0;
        GetWindowThreadProcessId(cached, &owner);
        if (!IsCaptionBubbleTitle(title) &&
            (owner == g_chromePid.load() || g_selfTest))
            return cached;
        g_chromeHwnd = nullptr;  // bubble or another browser: stale
    }
    struct Ctx {
        HWND found = nullptr;
        HWND fallback = nullptr;
        DWORD fallbackPid = 0;
        DWORD pid = 0;
    };
    Ctx ctx;
    ctx.pid = g_chromePid.load();
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = (Ctx*)lp;
        if (hwnd == g_main) return TRUE;
        wchar_t title[256];
        GetWindowTextW(hwnd, title, 256);
        if (wcsstr(title, L"EasyPlayer 음성") && IsChromeWidget(hwnd)) {
            DWORD wpid = 0;
            GetWindowThreadProcessId(hwnd, &wpid);
            if (c->pid && wpid == c->pid) {
                c->found = hwnd;
                return FALSE;
            }
            if (!c->fallback) {
                c->fallback = hwnd;
                c->fallbackPid = wpid;
            }
        }
        return TRUE;
    }, (LPARAM)&ctx);
    if (!ctx.found && ctx.fallback && !g_selfTest) {
        // Adopt a title-matched window only when its browser process
        // provably uses our dedicated profile (never another player's
        // or the user's own Chrome by title alone).
        if (IsDedicatedBrowserCmdline(
                ProcessCommandLine(ctx.fallbackPid), ChromeProfileDir())) {
            ctx.found = ctx.fallback;
            g_chromePid = ctx.fallbackPid;
            g_chromeLaunched = true;
        }
    }
    if (ctx.found) g_chromeHwnd = ctx.found;
    return ctx.found;
}
// The window exists before the page title is set; find it by the Chrome
// process id so the ghost attributes land before the first paint. The
// caption bubble (same browser pid) must never be taken for the audio
// window -- ghosting the bubble would leave the real window visible.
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
        wchar_t title[256] = {};
        GetWindowTextW(hwnd, title, 256);
        if (IsCaptionBubbleTitle(title) ||
            IsCaptionBubbleWindow(hwnd, nullptr, c->pid))
            return TRUE;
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
static bool IsGhostOk(HWND hwnd) {
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    COLORREF key = 0; BYTE alpha = 255; DWORD flags = 0;
    bool layered = GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags) &&
                   (flags & LWA_ALPHA) && alpha == 0;
    return layered && (ex & WS_EX_TOOLWINDOW) && (ex & WS_EX_TRANSPARENT) &&
           !(ex & WS_EX_APPWINDOW) && (ex & WS_EX_TOPMOST);
}
// Ghost EVERY audio window of the dedicated browser, not just the
// cached one: a duplicate window (forwarded launch, restored session)
// must never stay visible while the cached ghost looks fine. The
// caption bubble is excluded (the toggle owns its visibility). While
// the user has the caption settings page open, that one window stays
// normal and only stray audio windows are ghosted. Returns how many
// windows were fixed.
static int GhostAllChromeWindows() {
    DWORD pid = g_chromePid.load();
    if (!pid) {
        HWND w = FindChromeWindow();
        if (w) GetWindowThreadProcessId(w, &pid);
    }
    if (!pid) return 0;
    struct Ctx {
        DWORD pid;
        bool settingsOpen;
        int fixed = 0;
    };
    Ctx ctx{pid, g_captionSettingsOpen.load(), 0};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = (Ctx*)lp;
            DWORD wpid = 0;
            GetWindowThreadProcessId(hwnd, &wpid);
            if (wpid != c->pid || !IsChromeWidget(hwnd)) return TRUE;
            if (!(GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_VISIBLE))
                return TRUE;
            wchar_t title[256] = {};
            GetWindowTextW(hwnd, title, 256);
            if (IsCaptionBubbleTitle(title) ||
                IsCaptionBubbleWindow(hwnd, nullptr, c->pid))
                return TRUE;  // bubble: toggle owns it
            if (c->settingsOpen &&
                !wcsstr(title, L"EasyPlayer 음성")) {
                // Only the settings window/tab itself stays normal
                // (its title is the settings page, not the audio
                // page); audio windows are ghosted even while the
                // settings page is open.
                return TRUE;
            }
            if (!IsGhostOk(hwnd)) {
                MakeChromeGhost(hwnd);
                c->fixed++;
            }
            return TRUE;
        },
        (LPARAM)&ctx);
    return ctx.fixed;
}
// The window to show while caption settings are open: a dedicated-
// browser window whose title is the settings page (separate window,
// measured 2026-12-22) or the audio window after the settings tab
// took it over (title no longer the audio page). Never the audio
// window itself and never the bubble.
static HWND FindChromeSettingsWindow() {
    DWORD pid = g_chromePid.load();
    if (!pid) return nullptr;
    struct Ctx {
        DWORD pid;
        HWND found = nullptr;
    } ctx{pid};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = (Ctx*)lp;
            DWORD wpid = 0;
            GetWindowThreadProcessId(hwnd, &wpid);
            if (wpid != c->pid || !IsChromeWidget(hwnd)) return TRUE;
            if (!(GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_VISIBLE))
                return TRUE;
            wchar_t title[256] = {};
            GetWindowTextW(hwnd, title, 256);
            if (!title[0] || wcsstr(title, L"EasyPlayer 음성") ||
                IsCaptionBubbleTitle(title))
                return TRUE;
            c->found = hwnd;
            return FALSE;
        },
        (LPARAM)&ctx);
    return ctx.found;
}
static void ApplyChromeWindowMode() {
    if (g_captionSettingsOpen) {
        GhostAllChromeWindows();  // audio window(s) stay invisible
        if (HWND settings = FindChromeSettingsWindow())
            MakeChromeNormal(settings, true);
    } else {
        GhostAllChromeWindows();
    }
}
// While ghost-hidden, re-apply if Chrome reset the attributes (tab
// switch, its own show/hide, a duplicate window appearing). Called
// from the main timer, the bubble guard and the pref-apply guard;
// no focus steal. Returns true when something was fixed.
static bool EnsureChromeGhost() {
    if (!g_chromePid.load()) return false;
    return GhostAllChromeWindows() > 0;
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
        // Forwarding-stub check: if the launched pid already exited
        // while a dedicated browser lives, adopt it and ghost all of
        // its windows so no duplicate stays visible.
        if (!ProcessAlive(g_chromePid.load()) && ChromeRunning())
            ApplyChromeWindowMode();
    }).detach();
}

// Close the dedicated Chrome for good (graceful close of all its
// windows, verified, force-kill fallback). Used when the caption
// settings page was opened explicitly while captions are off: once
// its tab closes, Chrome goes away again instead of lingering as a
// ghost the user never asked for. Toggling captions off during
// playback deliberately keeps Chrome running (bubble hidden) so
// re-enabling is instant; a restart with captions saved off never
// launches it. Not gated on ChromeRunning(): a dead stub pid must
// not skip closing the real browser (v2.0.38).
static void CloseChromeIfCaptionOff() {
    if (g_set.captionOn) return;
    ShutdownDedicatedChrome("settings-closed");
}

// ---------- caption bubble window hide/show (the caption toggle) ----------
// The toggle hides/shows Chrome's floating Live Caption bubble window
// itself. The caption engine, the audio feed and the prefs are never
// touched, so turning captions back on cannot lose the bubble the way
// the pref flip (v2.0.3), stream restart (v2.0.4) and feed stop + page
// reload (v2.0.10) all did on the user's machine.
//
// Measured 2026-12-21 (session 1, Korean speech playing through the
// dedicated profile, window enumeration + screenshots):
//  - Bubble: class Chrome_WidgetWin_1, title "실시간 자막" (Korean UI;
//    "Live Caption" in English UI), owned by the SAME browser process
//    as the ghost audio window, rect 108,350 562x122,
//    style 0x16080080 (visible, no caption/thickframe),
//    exstyle 0x200109 (NOREDIRECTIONBITMAP|WINDOWEDGE|TOPMOST|
//    DLGMODALFRAME), not layered. The ghost window is the other
//    Chrome_WidgetWin_1 of that process (title "EasyPlayer 음성",
//    560x420, exstyle 0x2801A8, layered alpha 0). The caption settings
//    page is a tab inside the ghost window, not a separate window.
//  - SW_HIDE does NOT work: Chrome re-shows the bubble on almost every
//    caption update (37 re-shows in 12s of speech), so it would stay
//    visible/flicker no matter how fast a guard re-hides it.
//  - Layered alpha 0 DOES work: Chrome never reset the exstyle/alpha
//    in 12s of speech (0 resets), the bubble is completely invisible
//    in screenshots, audio/sync keep running, and restoring
//    alpha 255 + removing the layered style brings the bubble back
//    with the current caption text. WS_EX_TRANSPARENT is added while
//    hidden so the invisible bubble cannot swallow clicks meant for
//    the player underneath, and removed on show. Verified on the
//    real bubble: exstyle 0x200109 -> 0x280129 while hidden and
//    WindowFromPoint at the bubble center returns the player window
//    underneath; toggle on restores exstyle exactly. (WS_EX_NOACTIVATE
//    cannot be added after creation - SetWindowLongPtr silently
//    drops it - and is not needed with click-through. A same-process
//    fake window in session 0 also drops WS_EX_TRANSPARENT, so the
//    already-hidden check below keys on alpha 0 alone: the guard
//    must not re-apply every 150ms if a style bit is dropped.)
//  - The bubble window can be created after the toggle is already off
//    (first caption, new file, Chrome restart), so a guard thread
//    re-applies the desired state every 150ms. It only ever acts when
//    the bubble is in the wrong state, and logs each action.
static void CaptionToggleLog(const std::string& line);  // defined below
static bool IsCaptionBubbleTitle(const wchar_t* title) {
    return wcsstr(title, L"실시간 자막") != nullptr ||
           wcsstr(title, L"Live Caption") != nullptr;
}
static bool IsCaptionBubbleWindow(HWND hwnd, HWND ghost, DWORD browserPid) {
    if (!hwnd || hwnd == ghost || hwnd == g_main) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!browserPid || pid != browserPid) return false;
    if (!IsChromeWidget(hwnd)) return false;
    wchar_t title[256];
    GetWindowTextW(hwnd, title, 256);
    if (IsCaptionBubbleTitle(title)) return true;
    // Other Chrome UI languages: same-process topmost widget window
    // with no caption frame and no app-window presence. The ghost /
    // settings window has WS_CAPTION and is excluded above anyway;
    // the user's own Chrome is a different process.
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    return (ex & WS_EX_TOPMOST) && !(style & WS_CAPTION) &&
           !(style & WS_THICKFRAME) && !(ex & WS_EX_APPWINDOW) &&
           (style & WS_VISIBLE);
}
static std::vector<HWND> FindCaptionBubbles() {
    HWND ghost = FindChromeWindow();
    if (!ghost) ghost = FindChromeWindowEarly();
    if (ghost) {
        // Never mistake the bubble itself for the ghost window (the
        // early finder matches by pid + visible widget only).
        wchar_t title[256];
        GetWindowTextW(ghost, title, 256);
        if (IsCaptionBubbleTitle(title)) ghost = nullptr;
    }
    DWORD browserPid = g_chromePid.load();
    if (ghost) {
        DWORD pid = 0;
        GetWindowThreadProcessId(ghost, &pid);
        if (pid) browserPid = pid;
    }
    std::vector<HWND> out;
    if (!browserPid) return out;
    struct Ctx {
        HWND ghost;
        DWORD pid;
        std::vector<HWND>* out;
    };
    Ctx ctx{ghost, browserPid, &out};
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = (Ctx*)lp;
        if (IsCaptionBubbleWindow(hwnd, c->ghost, c->pid))
            c->out->push_back(hwnd);
        return TRUE;
    }, (LPARAM)&ctx);
    return out;
}
// Returns true when the window state actually changed.
static bool HideCaptionBubble(HWND hwnd) {
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    COLORREF key = 0; BYTE alpha = 255; DWORD flags = 0;
    bool layered = GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags) &&
                   (flags & LWA_ALPHA);
    if (layered && alpha == 0) return false;  // already hidden by us
    ex |= WS_EX_LAYERED | WS_EX_TRANSPARENT;
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
    SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                     SWP_FRAMECHANGED);
    return true;
}
static bool ShowCaptionBubble(HWND hwnd) {
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    COLORREF key = 0; BYTE alpha = 255; DWORD flags = 0;
    bool layered = GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags) &&
                   (flags & LWA_ALPHA);
    if (!layered || alpha != 0) return false;  // not hidden by us
    // Restore opacity before dropping the layered style, otherwise
    // the window would stay invisible in its normal state.
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    ex &= ~(WS_EX_LAYERED | WS_EX_TRANSPARENT);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                     SWP_FRAMECHANGED);
    return true;
}
// Apply g_set.captionOn to every bubble window. Returns how many
// windows changed state. Safe to call from any thread.
static int ApplyCaptionBubbleVisibility(bool forceLog) {
    int acted = 0;
    for (HWND hwnd : FindCaptionBubbles()) {
        bool changed = g_set.captionOn ? ShowCaptionBubble(hwnd)
                                       : HideCaptionBubble(hwnd);
        if (!changed) continue;
        acted++;
        static std::atomic<long long> lastLogMs{0};
        long long now = NowMs();
        if (forceLog || now - lastLogMs.load() > 2000) {
            lastLogMs = now;
            LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            COLORREF key = 0; BYTE alpha = 255; DWORD flags = 0;
            bool layered =
                GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags) &&
                (flags & LWA_ALPHA);
            RECT rc;
            GetWindowRect(hwnd, &rc);
            char b[256];
            snprintf(b, sizeof b,
                     "bubble %s: hwnd=0x%llx vis=%d alpha=%d layered=%d "
                     "exstyle=0x%llx rect=%ld,%ld %ldx%ld",
                     g_set.captionOn ? "shown" : "hidden",
                     (unsigned long long)(uintptr_t)hwnd,
                     IsWindowVisible(hwnd) ? 1 : 0,
                     layered ? (int)alpha : -1, layered ? 1 : 0,
                     (unsigned long long)ex, rc.left, rc.top,
                     rc.right - rc.left, rc.bottom - rc.top);
            CaptionToggleLog(b);
        }
    }
    return acted;
}
static void BubbleStateForReport(int& count, int& alpha, long long& ex) {
    auto bubbles = FindCaptionBubbles();
    count = (int)bubbles.size();
    alpha = -1;
    ex = 0;
    if (!bubbles.empty()) {
        HWND hwnd = bubbles[0];
        ex = (long long)GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        COLORREF key = 0; BYTE a = 255; DWORD flags = 0;
        if (GetLayeredWindowAttributes(hwnd, &key, &a, &flags) &&
            (flags & LWA_ALPHA))
            alpha = a;
    }
}
static std::atomic<bool> g_bubbleGuardStarted{false};
static void StartCaptionBubbleGuard() {
    if (g_bubbleGuardStarted.exchange(true)) return;
    std::thread([]() {
        while (g_running) {
            ApplyCaptionBubbleVisibility(false);
            // Any duplicate/reset audio window is re-ghosted within
            // 150ms, so a Chrome window can never sit visible.
            EnsureChromeGhost();
            Sleep(150);
        }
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
    // Only probe CDP when the dedicated browser is actually running:
    // DevToolsActivePort outlives it, and probing the stale port
    // burned ~10s of timeouts before launching (measured 2026-12-22).
    if (!FindDedicatedBrowserPids(profile).empty()) {
        for (int attempt = 0; attempt < 3; attempt++) {
            if (OpenCaptionSettingsViaCdp(profile)) return true;
            Sleep(400);
        }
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
// The main-bar/menu toggle hides/shows Chrome's floating Live Caption
// bubble window itself (see the bubble section above for the measured
// window identity and why alpha 0, not SW_HIDE). It is NOT the ghost
// audio window, and it never touches the caption engine, the audio
// feed or the prefs. Three earlier mechanisms all failed on the
// user's machine at turning captions back on:
//  - v2.0.3 flipped live_caption_enabled off/on via CDP: pref restored
//    but the bubble never returned for the playing media session.
//  - v2.0.4 additionally restarted the audio stream on re-enable:
//    still no bubble.
//  - v2.0.10 kept the pref on, stopped the audio feed when off and
//    reloaded the whole audio page when on: user report 2026-12-21
//    "번역 아직도 한번끄면 다시 안나와" - still no bubble.
// The CDP pref machinery below is now only for the 음성인식·번역
// settings (language/translate) and for re-arming a pref an older
// version left off at startup. Language/translate changes still
// reload the audio page after the pref apply so recognition restarts
// in the new language; the bubble guard keeps the bubble hidden
// across that reload when the toggle is off.
// The four Chrome caption preferences EasyPlayer manages (음성인식·번역 tab).
struct CaptionPrefs {
    bool captionOn = true;
    bool translateOn = true;
    std::string lang = "ko-KR";    // live_caption_language
    std::string target = "ko";     // live_translate_target_language
    bool operator==(const CaptionPrefs& o) const {
        return captionOn == o.captionOn && translateOn == o.translateOn &&
               lang == o.lang && target == o.target;
    }
    bool operator!=(const CaptionPrefs& o) const { return !(*this == o); }
};
static CaptionPrefs CaptionPrefsFromSettings() {
    // The live_caption_enabled pref itself is ALWAYS kept on. Turning
    // captions off by flipping the pref killed the caption engine for
    // the rest of the session (v2.0.3-v2.0.10, see section header).
    // The toggle only hides/shows the bubble window (see
    // SetChromeCaption), so the engine is never torn down.
    return CaptionPrefs{true, g_set.translateOn,
                        g_set.captionLang, g_set.translateLang};
}
static std::string CaptionPrefsToString(const CaptionPrefs& c) {
    return std::string("caption=") + (c.captionOn ? "true" : "false") +
           ";translate=" + (c.translateOn ? "true" : "false") +
           ";lang=" + c.lang + ";target=" + c.target;
}
static bool ParseCaptionPrefsString(const std::string& v, CaptionPrefs& out) {
    // "caption=true;translate=false;lang=ko-KR;target=ko"
    if (v.rfind("caption=", 0) != 0) return false;
    auto field = [&](const char* k) {
        std::string key = std::string(k) + "=";
        size_t p = v.find(key);
        if (p == std::string::npos) return std::string();
        p += key.size();
        size_t e = v.find(';', p);
        return v.substr(p, e == std::string::npos ? std::string::npos : e - p);
    };
    out.captionOn = field("caption") == "true";
    out.translateOn = field("translate") == "true";
    out.lang = field("lang");
    out.target = field("target");
    return !out.lang.empty() && !out.target.empty();
}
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
static bool ParsePrefBool(const std::string& json, const char* key, bool& out) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = json.find(k);
    if (p == std::string::npos) return false;
    p = json.find(':', p + k.size());
    if (p == std::string::npos) return false;
    while (p + 1 < json.size() && (json[p + 1] == ' ' || json[p + 1] == '\t')) p++;
    if (json.compare(p + 1, 4, "true") == 0) { out = true; return true; }
    if (json.compare(p + 1, 5, "false") == 0) { out = false; return true; }
    return false;
}
static bool ParsePrefString(const std::string& json, const char* key,
                            std::string& out) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = json.find(k);
    if (p == std::string::npos) return false;
    p = json.find(':', p + k.size());
    if (p == std::string::npos) return false;
    p = json.find('"', p);
    if (p == std::string::npos) return false;
    size_t e = json.find('"', p + 1);
    if (e == std::string::npos) return false;
    out = json.substr(p + 1, e - p - 1);
    return !out.empty();
}
// Reads the four prefs from the profile Preferences file. Returns false
// when the file or the caption keys are missing.
static bool ReadCaptionPrefsFromProfile(CaptionPrefs& out) {
    std::wstring path = ChromeProfileDir() + L"\\Default\\Preferences";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    std::string s;
    char buf[65536];
    DWORD got = 0;
    while (s.size() < 8 * 1024 * 1024 &&
           ReadFile(f, buf, sizeof buf, &got, nullptr) && got > 0)
        s.append(buf, got);
    CloseHandle(f);
    bool ok = ParsePrefBool(s, "live_caption_enabled", out.captionOn);
    ok = ParsePrefBool(s, "live_translate_enabled", out.translateOn) && ok;
    ok = ParsePrefString(s, "live_caption_language", out.lang) && ok;
    ok = ParsePrefString(s, "live_translate_target_language", out.target) && ok;
    return ok;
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
    bool Open(int port, const std::string& path, DWORD timeoutMs = 5000) {
        session = WinHttpOpen(L"EasyPlayer", WINHTTP_ACCESS_TYPE_NO_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session) return false;
        connect = WinHttpConnect(session, L"127.0.0.1", (INTERNET_PORT)port, 0);
        if (!connect) return false;
        request = WinHttpOpenRequest(connect, L"GET", Utf8ToWide(path).c_str(),
                                     nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
        if (!request) return false;
        DWORD timeout = timeoutMs;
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
// Unescape a JSON string body (the part between the quotes) to UTF-8.
// Handles \\uXXXX including surrogate pairs: translated subtitle text
// comes back through here, so a naive copy would corrupt Korean text
// whenever Chrome escapes it.
static std::string JsonUnescape(const std::string& in) {
    std::string out;
    auto hex4 = [&](size_t pos, unsigned& cp) {
        if (pos + 4 > in.size()) return false;
        cp = 0;
        for (int i = 0; i < 4; i++) {
            char c = in[pos + i];
            cp <<= 4;
            if (c >= '0' && c <= '9') cp += (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') cp += (unsigned)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') cp += (unsigned)(c - 'A' + 10);
            else return false;
        }
        return true;
    };
    auto appendCp = [&](unsigned cp) {
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) {
            out += (char)(0xC0 | (cp >> 6));
            out += (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += (char)(0xE0 | (cp >> 12));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        } else {
            out += (char)(0xF0 | (cp >> 18));
            out += (char)(0x80 | ((cp >> 12) & 0x3F));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        }
    };
    for (size_t i = 0; i < in.size(); i++) {
        if (in[i] != '\\' || i + 1 >= in.size()) { out += in[i]; continue; }
        char e = in[++i];
        switch (e) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u': {
            unsigned cp = 0;
            if (!hex4(i + 1, cp)) { out += 'u'; break; }
            i += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < in.size() &&
                in[i + 1] == '\\' && in[i + 2] == 'u') {
                unsigned lo = 0;
                if (hex4(i + 3, lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    i += 6;
                }
            }
            appendCp(cp);
            break;
        }
        default: out += e; break;  // \" \\ \/
        }
    }
    return out;
}
// Evaluate JS, return its string value (our expressions return simple
// ASCII status strings, or JSON text for subtitle translation).
// Skips CDP event messages until the reply id. userGesture=true makes
// Runtime.evaluate count as a user gesture, which Chrome's Translator
// API requires before it downloads a language pack (measured
// 2026-12-21: without it create() throws NotAllowedError
// "Requires a user gesture when availability is \"downloadable\"").
static int CdpEval(CdpWs& ws, int& nextId, const std::string& expr,
                   std::string& value, bool userGesture = false) {
    int id = nextId++;
    std::string req = "{\"id\":" + std::to_string(id) +
        ",\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"" +
        JsonEscape(expr) + "\",\"returnByValue\":true,\"awaitPromise\":true" +
        (userGesture ? ",\"userGesture\":true" : "") + "}}";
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
        std::string raw;
        for (size_t k = p; k < msg.size(); k++) {
            if (msg[k] == '\\' && k + 1 < msg.size()) {
                raw += msg[k];
                raw += msg[++k];
                continue;
            }
            if (msg[k] == '"') break;
            raw += msg[k];
        }
        value = JsonUnescape(raw);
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
    "const g=k=>new Promise(res=>chrome.settingsPrivate.getPref("
    "'accessibility.captions.'+k,p=>res(p&&p.value)));"
    "Promise.all([g('live_caption_enabled'),g('live_translate_enabled'),"
    "g('live_caption_language'),g('live_translate_target_language')])"
    ".then(a=>r('caption='+a[0]+';translate='+a[1]+';lang='+a[2]+"
    "';target='+a[3]));}catch(e){r('err:'+e.message)}})";
static std::string SanitizeLangCode(const std::string& v, const char* fallback) {
    if (v.empty() || v.size() > 16) return fallback;
    for (char c : v)
        if (!isalnum((unsigned char)c) && c != '-') return fallback;
    return v;
}
static std::string CaptionSetPrefJs(const CaptionPrefs& d) {
    std::string lang = SanitizeLangCode(d.lang, "ko-KR");
    std::string target = SanitizeLangCode(d.target, "ko");
    return std::string(
        "new Promise(r=>{try{const sp=chrome.settingsPrivate;let n=0,errs=[];"
        "const done=()=>{if(chrome.runtime.lastError)"
        "errs.push(chrome.runtime.lastError.message);"
        "if(++n===4)r('set:'+(errs.length?errs.join(','):'ok'))};"
        "sp.setPref('accessibility.captions.live_caption_enabled',") +
        (d.captionOn ? "true" : "false") +
        ",done);sp.setPref('accessibility.captions.live_translate_enabled'," +
        (d.translateOn ? "true" : "false") +
        ",done);sp.setPref('accessibility.captions.live_caption_language','" +
        lang +
        "',done);sp.setPref("
        "'accessibility.captions.live_translate_target_language','" +
        target + "',done);}catch(e){r('err:'+e.message)}})";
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
static bool SetChromeCaptionPrefs(const CaptionPrefs& desired) {
    CaptionToggleLog("apply desired=" + CaptionPrefsToString(desired));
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
                // Primary: settingsPrivate get/set prefs (all four).
                bool sawPrefs = false;
                bool nonCaptionMismatch = false;
                for (int i = 0; i < 25 && !ok; i++) {
                    int r = CdpEval(ws, nextId, kCaptionGetPrefJs, v);
                    if (r < 0) break;
                    CaptionPrefs cur;
                    if (r > 0 && ParseCaptionPrefsString(v, cur)) {
                        sawPrefs = true;
                        CaptionToggleLog("getPref: " + v);
                        if (cur == desired) { ok = true; break; }
                        nonCaptionMismatch =
                            cur.translateOn != desired.translateOn ||
                            cur.lang != desired.lang ||
                            cur.target != desired.target;
                        std::string sv;
                        if (CdpEval(ws, nextId, CaptionSetPrefJs(desired), sv) > 0)
                            CaptionToggleLog("setPref: " + sv);
                        for (int k = 0; k < 40; k++) {
                            Sleep(300);
                            CaptionPrefs now;
                            if (CdpEval(ws, nextId, kCaptionGetPrefJs, v) > 0 &&
                                ParseCaptionPrefsString(v, now) &&
                                now == desired) {
                                ok = true;
                                break;
                            }
                        }
                        if (!ok)
                            CaptionToggleLog("getPref after set: " + v);
                        break;
                    }
                    if (r > 0 && !v.empty() && v != "not-ready") {
                        CaptionToggleLog("getPref: " + v);
                        if (v.rfind("err:", 0) == 0) break;
                    }
                    v.clear();
                    Sleep(400);
                }
                if (!ok && !(sawPrefs && nonCaptionMismatch)) {
                // DOM fallback flips only the caption toggle; a language/
                // translate mismatch cannot be fixed this way, so that
                // case reports failure instead of pretending success.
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
                    if (cur == desired.captionOn) {
                        ok = true;
                    } else if (CdpEval(ws, nextId, kCaptionClickJs, v) > 0 &&
                               v == "clicked") {
                        CaptionToggleLog("clicked");
                        for (int i = 0; i < 40; i++) {
                            Sleep(300);
                            if (CdpEval(ws, nextId, kCaptionFindJs, v) > 0 &&
                                v == (desired.captionOn ? "checked=true"
                                                        : "checked=false")) {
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

struct CaptionApplyRequest {
    CaptionPrefs prefs;
    CaptionPrefs prev;        // restored in settings if applying fails
    bool restartOnDone = false;  // reload audio page after apply (language change)
};
static std::mutex g_captionApplyMu;
static bool g_captionApplyHasPending = false;
static CaptionApplyRequest g_captionApplyPending;
static std::atomic<bool> g_captionApplyBusy{false};
// Read by WM_APP_CAPTION_TOGGLE_DONE: whether to schedule the audio
// page reload (language/translate change), and what to revert to on
// failure.
static std::atomic<bool> g_captionRestartOnDone{false};
static CaptionPrefs g_captionPrevPrefs;
static void RequestCaptionPrefApply(const CaptionPrefs& prefs,
                                    const CaptionPrefs& prev,
                                    bool restartOnDone) {
    // Captions off + Chrome not running: do not launch Chrome just to
    // write prefs (v2.0.30). The saved settings are the desired state;
    // EnsureChromeForCaptions syncs them when captions are turned on.
    if (g_selfTest ||
        (!g_set.captionOn && !ChromeRunning() && !g_captionSettingsOpen)) {
        CaptionToggleLog("pref apply skipped: captions off, chrome not running");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_captionApplyMu);
        g_captionApplyPending = CaptionApplyRequest{prefs, prev, restartOnDone};
        g_captionApplyHasPending = true;
    }
    if (g_captionApplyBusy.exchange(true)) return;
    std::thread([]() {
        for (;;) {
            CaptionApplyRequest req;
            {
                std::lock_guard<std::mutex> lk(g_captionApplyMu);
                if (!g_captionApplyHasPending) break;
                req = g_captionApplyPending;
                g_captionApplyHasPending = false;
            }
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
            bool ok = SetChromeCaptionPrefs(req.prefs);
            guardStop = true;
            guard.join();
            if (guardFixes.load() > 0)
                CaptionToggleLog("ghost guard re-applied x" +
                                 std::to_string(guardFixes.load()));
            g_captionRestartOnDone = req.restartOnDone;
            {
                std::lock_guard<std::mutex> lk(g_captionApplyMu);
                g_captionPrevPrefs = req.prev;
            }
            if (g_main)
                PostMessageW(g_main, WM_APP_CAPTION_TOGGLE_DONE,
                             ok ? 1 : 0, (LPARAM)(req.prefs.captionOn ? 1 : 0));
            std::lock_guard<std::mutex> lk(g_captionApplyMu);
            if (!g_captionApplyHasPending) break;
        }
        g_captionApplyBusy = false;
        // A request that arrived just as the loop drained.
        bool again = false;
        CaptionApplyRequest req;
        {
            std::lock_guard<std::mutex> lk(g_captionApplyMu);
            again = g_captionApplyHasPending;
            if (again) req = g_captionApplyPending;
        }
        if (again) RequestCaptionPrefApply(req.prefs, req.prev, req.restartOnDone);
    }).detach();
}
// Apply the caption toggle state (definition below): turning on
// launches Chrome lazily if needed, then hide/show the bubble window;
// the guard thread keeps applying it to bubbles created later.
static void ApplyCaptionToggleState(bool prevCaptionOn);
static void SetChromeCaption(bool on) {
    bool prev = g_set.captionOn;
    g_set.captionOn = on;
    SaveSettings();
    ApplyCaptionToggleState(prev);
    if (g_main) PostMessageW(g_main, WM_APP_UPDATE, 0, 0);
}
static void ToggleChromeCaption() { SetChromeCaption(!g_set.captionOn); }
// If the saved caption prefs disagree with the profile (user changed
// them in Chrome settings), re-apply the saved state at startup.
// On upgrade from v2.0.x (no saved language yet) adopt the profile's
// language/translate values instead of overwriting the user's choice.
static void SyncCaptionPrefOnStartup() {
    CaptionPrefs pref;
    if (!ReadCaptionPrefsFromProfile(pref)) return;
    if (!g_settingsHadCaptionLang) {
        g_set.translateOn = pref.translateOn;
        g_set.captionLang = pref.lang;
        g_set.translateLang = pref.target;
        SaveSettings();
    }
    CaptionPrefs want = CaptionPrefsFromSettings();
    if (pref != want) {
        // Includes pref left off by an older version's toggle: arm it
        // again. The bubble itself is governed by the toggle's
        // hide/show of the bubble window.
        CaptionPrefs prev = want;
        prev.captionOn = g_set.captionOn;
        RequestCaptionPrefApply(want, prev, false);
    }
}

// Launch Chrome if captions are on and it is not running yet.
// Returns true when Chrome is running (already or newly launched).
// With captions off this is a no-op and never starts Chrome: startup,
// playback and the toggle-off state all stay Chrome-free until the
// user turns captions on (v2.0.30, user request). A newly launched
// audio page connects over /events and the server sends it a load
// command at the current playback position, so turning captions on
// mid-playback attaches the stream in sync; the window is ghosted
// before first paint like any other launch.
static bool EnsureChromeForCaptions() {
    // Selftest never launches the real Chrome (user profile); the
    // launch decision is unit-checked there and the actual launch is
    // verified on the GUI surface.
    if (g_selfTest) return false;
    if (!ShouldLaunchChromeForCaptions(g_set.captionOn, ChromeRunning()))
        return ChromeRunning();
    std::wstring err;
    if (!LaunchChrome(err)) {
        CaptionToggleLog("chrome launch for captions failed");
        return false;
    }
    ApplyChromeWindowModeSoon();  // always ghost-hidden
    SyncCaptionPrefOnStartup();   // re-arm pref / apply saved language
    CaptionToggleLog("chrome launched for captions");
    return true;
}

// ---------- file association (user opt-in only, per extension) ----------
// Never registered during install or on first launch. easyinstall calls
// "<exe> --register" during install; that is a no-op. Registration
// happens only when the user checks extensions in the 동영상/음악 파일
// 연결 settings tabs and presses 확인/적용.
//
// Windows 11 method (v2.0.36, user request; same approach as the
// user's EasyZip/EasyPic): OpenWithProgids alone only puts the app
// in the "연결 프로그램" list -- it never becomes the default, which
// is why the old registration "did not connect". A checked
// extension now gets the full Windows 11 registration:
//   1. ProgID (EasyPlayer.Video / EasyPlayer.Audio) with
//      FriendlyTypeName/EditFlags/DefaultIcon/shell open command.
//   2. Capabilities (Software\EasyPlayer\Capabilities\
//      FileAssociations) + RegisteredApplications, so the app
//      appears in 설정 > 기본 앱 (deep link
//      ms-settings:defaultapps?registeredAppUser=EasyPlayer).
//   3. UserChoice ProgId + matching Hash under Explorer\FileExts,
//      so Windows accepts EasyPlayer as the actual default at
//      once. The hash algorithm is the reverse-engineered
//      Windows 10/11 one documented by Mozilla
//      (WindowsUserChoice.cpp) / PS-SFTA / SetUserFTA, ported
//      from EasyZip's UserChoiceHash: MD5 over the lowercase
//      UTF-16 string ext+SID+ProgId+key-write-time(minute)+
//      "User Choice set via Windows User Experience {D18B6DD5-…}",
//      scrambled by two 32-bit mixers, XORed, Base64.
// Unchecking removes only EasyPlayer's own entries; a UserChoice
// pointing at another program is never touched (it is only
// deleted when it points at EasyPlayer, so Windows falls back).
static const wchar_t* kVideoProgId = L"EasyPlayer.Video";
static const wchar_t* kAudioProgId = L"EasyPlayer.Audio";
static void RegSetString(const std::wstring& key, const wchar_t* name,
                         const std::wstring& val) {
    HKEY h = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &h, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(h, name, 0, REG_SZ, (const BYTE*)val.c_str(),
                       (DWORD)((val.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(h);
    }
}
static void RegSetDword(const std::wstring& key, const wchar_t* name,
                        DWORD val) {
    HKEY h = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &h, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(h, name, 0, REG_DWORD, (const BYTE*)&val,
                       sizeof(DWORD));
        RegCloseKey(h);
    }
}
static void RegDeleteValueIn(const std::wstring& key, const wchar_t* name) {
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_SET_VALUE,
                      &h) == ERROR_SUCCESS) {
        RegDeleteValueW(h, name);
        RegCloseKey(h);
    }
}
static bool ReadRegString(const std::wstring& key, const wchar_t* name,
                          std::wstring& out) {
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_READ, &h) !=
        ERROR_SUCCESS)
        return false;
    wchar_t buf[512] = {};
    DWORD sz = sizeof buf;
    LONG r = RegQueryValueExW(h, name, nullptr, nullptr, (BYTE*)buf, &sz);
    RegCloseKey(h);
    if (r != ERROR_SUCCESS) return false;
    out = buf;
    return true;
}
static bool IsAssocRegistered(const wchar_t* ext, const wchar_t* progId) {
    HKEY h = nullptr;
    std::wstring key = std::wstring(L"Software\\Classes\\") + ext +
                       L"\\OpenWithProgids";
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_READ, &h) !=
        ERROR_SUCCESS)
        return false;
    DWORD type = 0;
    LONG r = RegQueryValueExW(h, progId, nullptr, &type, nullptr, nullptr);
    RegCloseKey(h);
    return r == ERROR_SUCCESS;
}

// --- UserChoice hash (EasyZip port; see section comment) ---
static std::wstring GetCurrentUserSid() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return L"";
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0) {
        CloseHandle(token);
        return L"";
    }
    std::vector<unsigned char> bytes(size);
    if (!GetTokenInformation(token, TokenUser, bytes.data(), size, &size)) {
        CloseHandle(token);
        return L"";
    }
    CloseHandle(token);
    wchar_t* rawSid = nullptr;
    if (!ConvertSidToStringSidW(
            reinterpret_cast<PTOKEN_USER>(bytes.data())->User.Sid, &rawSid))
        return L"";
    std::wstring sid(rawSid);
    LocalFree(rawSid);
    return sid;
}
static bool CngMd5(const unsigned char* data, ULONG len, DWORD out[4]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, nullptr,
                                    0) < 0)
        return false;
    bool ok = false;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
        if (BCryptHashData(hash, const_cast<unsigned char*>(data), len,
                           0) >= 0 &&
            BCryptFinishHash(hash, reinterpret_cast<unsigned char*>(out),
                             16, 0) >= 0)
            ok = true;
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}
static std::wstring GenerateUserChoiceHash(const std::wstring& ext,
                                           const std::wstring& sid,
                                           const std::wstring& progId,
                                           SYSTEMTIME timestamp) {
    timestamp.wSecond = 0;  // Windows truncates to the minute
    timestamp.wMilliseconds = 0;
    FILETIME ft{};
    if (!SystemTimeToFileTime(&timestamp, &ft)) return L"";
    static const wchar_t userExperience[] =
        L"User Choice set via Windows User Experience "
        L"{D18B6DD5-6124-4341-9318-804003BAFA0B}";
    wchar_t buffer[1024];
    int len = _snwprintf_s(buffer, _countof(buffer), _TRUNCATE,
                           L"%s%s%s%08lx%08lx%s", ext.c_str(), sid.c_str(),
                           progId.c_str(), ft.dwHighDateTime,
                           ft.dwLowDateTime, userExperience);
    if (len < 0) return L"";
    std::wstring input(buffer, (size_t)len);
    CharLowerW(const_cast<wchar_t*>(input.c_str()));
    const unsigned char* bytes =
        reinterpret_cast<const unsigned char*>(input.c_str());
    int byteCount = (int)((input.length() + 1) * sizeof(wchar_t));
    int blockCount = byteCount / (int)(sizeof(DWORD) * 2);
    if (blockCount == 0) return L"";
    DWORD md5[4] = {};
    if (!CngMd5(bytes, (ULONG)byteCount, md5)) return L"";
    const DWORD c0s[2][5] = {
        {md5[0] | 1, 0xCF98B111u, 0x87085B9Fu, 0x12CEB96Du, 0x257E1D83u},
        {md5[1] | 1, 0xA27416F5u, 0xD38396FFu, 0x7C932B89u, 0xBFA49F69u}};
    const DWORD c1s[2][5] = {
        {md5[0] | 1, 0xEF0569FBu, 0x689B6B9Fu, 0x79F8A395u, 0xC3EFEA97u},
        {md5[1] | 1, 0xC31713DBu, 0xDDCD1F0Fu, 0x59C3AF2Du, 0x35BD1EC9u}};
    auto wordSwap = [](DWORD v) { return (v >> 16) | (v << 16); };
    DWORD h0 = 0, h1 = 0, h0Acc = 0, h1Acc = 0;
    for (int i = 0; i < blockCount; i++) {
        for (int j = 0; j < 2; j++) {
            DWORD in = 0;
            memcpy(&in, &bytes[(i * 2 + j) * sizeof(DWORD)], sizeof(DWORD));
            h0 += in;
            h0 *= c0s[j][0];
            h0 = wordSwap(h0) * c0s[j][1];
            h0 = wordSwap(h0) * c0s[j][2];
            h0 = wordSwap(h0) * c0s[j][3];
            h0 = wordSwap(h0) * c0s[j][4];
            h0Acc += h0;
            h1 += in;
            h1 = wordSwap(h1) * c1s[j][1] + h1 * c1s[j][0];
            h1 = (h1 >> 16) * c1s[j][2] + h1 * c1s[j][3];
            h1 = wordSwap(h1) * c1s[j][4] + h1;
            h1Acc += h1;
        }
    }
    DWORD hash[2] = {h0 ^ h1, h0Acc ^ h1Acc};
    DWORD base64Len = 0;
    if (!CryptBinaryToStringW(reinterpret_cast<const unsigned char*>(hash),
                              sizeof(hash),
                              CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                              nullptr, &base64Len))
        return L"";
    std::vector<wchar_t> base64(base64Len);
    if (!CryptBinaryToStringW(reinterpret_cast<const unsigned char*>(hash),
                              sizeof(hash),
                              CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                              base64.data(), &base64Len))
        return L"";
    return std::wstring(base64.data());
}
static std::wstring UserChoiceKeyPath(const wchar_t* ext) {
    return std::wstring(
               L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer"
               L"\\FileExts\\") +
           ext + L"\\UserChoice";
}
static bool IsUserChoiceHashValid(const wchar_t* ext,
                                  const std::wstring& sid) {
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, UserChoiceKeyPath(ext).c_str(), 0,
                      KEY_READ, &h) != ERROR_SUCCESS)
        return false;
    FILETIME lastWrite{};
    bool ok = RegQueryInfoKeyW(h, nullptr, nullptr, nullptr, nullptr,
                               nullptr, nullptr, nullptr, nullptr, nullptr,
                               nullptr, &lastWrite) == ERROR_SUCCESS;
    RegCloseKey(h);
    std::wstring progId, storedHash;
    if (!ok || !ReadRegString(UserChoiceKeyPath(ext), L"ProgId", progId) ||
        !ReadRegString(UserChoiceKeyPath(ext), L"Hash", storedHash) ||
        progId.empty() || storedHash.empty())
        return false;
    SYSTEMTIME st{};
    if (!FileTimeToSystemTime(&lastWrite, &st)) return false;
    std::wstring computed = GenerateUserChoiceHash(ext, sid, progId, st);
    return !computed.empty() &&
           CompareStringOrdinal(computed.c_str(), -1, storedHash.c_str(),
                                -1, FALSE) == CSTR_EQUAL;
}
// True when Windows really treats EasyPlayer as the default for
// this extension (UserChoice ProgId is ours and its Hash verifies).
static bool IsAssocDefault(const wchar_t* ext, const wchar_t* progId) {
    std::wstring current;
    if (!ReadRegString(UserChoiceKeyPath(ext), L"ProgId", current) ||
        current != progId)
        return false;
    std::wstring sid = GetCurrentUserSid();
    return !sid.empty() && IsUserChoiceHashValid(ext, sid);
}
static bool SetUserChoice(const wchar_t* ext, const wchar_t* progId) {
    std::wstring sid = GetCurrentUserSid();
    if (sid.empty()) return false;
    std::wstring keyPath = UserChoiceKeyPath(ext);
    // The UserChoice key denies Set Value to the user, so delete
    // and recreate it (the Firefox/Chrome/EasyZip approach).
    // Retry when a minute boundary is crossed while writing.
    for (int attempt = 0; attempt < 5; attempt++) {
        RegDeleteTreeW(HKEY_CURRENT_USER, keyPath.c_str());
        HKEY h = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, keyPath.c_str(), 0, nullptr,
                            0, KEY_WRITE | KEY_READ, nullptr, &h,
                            nullptr) != ERROR_SUCCESS)
            return false;
        bool ok = RegSetValueExW(
                      h, L"ProgId", 0, REG_SZ, (const BYTE*)progId,
                      (DWORD)((wcslen(progId) + 1) * sizeof(wchar_t))) ==
                  ERROR_SUCCESS;
        FILETIME lastWrite{};
        if (ok)
            ok = RegQueryInfoKeyW(h, nullptr, nullptr, nullptr, nullptr,
                                  nullptr, nullptr, nullptr, nullptr,
                                  nullptr, nullptr,
                                  &lastWrite) == ERROR_SUCCESS;
        SYSTEMTIME st{};
        std::wstring hash;
        if (ok && FileTimeToSystemTime(&lastWrite, &st))
            hash = GenerateUserChoiceHash(ext, sid, progId, st);
        if (ok && !hash.empty())
            ok = RegSetValueExW(
                     h, L"Hash", 0, REG_SZ, (const BYTE*)hash.c_str(),
                     (DWORD)((hash.size() + 1) * sizeof(wchar_t))) ==
                 ERROR_SUCCESS;
        else
            ok = false;
        RegCloseKey(h);
        if (ok && IsUserChoiceHashValid(ext, sid)) return true;
    }
    return false;
}
static void DeleteUserChoiceIfOurs(const wchar_t* ext,
                                   const wchar_t* progId) {
    auto ours = [&](const std::wstring& p) {
        return p == progId || p == kVideoProgId || p == kAudioProgId;
    };
    std::wstring base =
        std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion"
                     L"\\Explorer\\FileExts\\") +
        ext;
    std::wstring current;
    if (ReadRegString(base + L"\\UserChoice", L"ProgId", current) &&
        ours(current))
        RegDeleteTreeW(HKEY_CURRENT_USER, (base + L"\\UserChoice").c_str());
    // Windows 11 24H2+ also keeps UserChoiceLatest.
    current.clear();
    if ((ReadRegString(base + L"\\UserChoiceLatest\\ProgId", L"ProgId",
                       current) ||
         ReadRegString(base + L"\\UserChoiceLatest\\ProgId", nullptr,
                       current)) &&
        ours(current))
        RegDeleteTreeW(HKEY_CURRENT_USER,
                       (base + L"\\UserChoiceLatest").c_str());
}

static void WriteProgId(const wchar_t* progId, const wchar_t* friendly) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" \"%1\"";
    std::wstring icon = L"\"" + std::wstring(exe) + L"\",0";
    std::wstring base = std::wstring(L"Software\\Classes\\") + progId;
    RegSetString(base, nullptr, friendly);
    RegSetString(base, L"FriendlyTypeName", friendly);
    RegSetDword(base, L"EditFlags", 0x00010000);  // FTA_OpenIsSafe
    RegSetString(base + L"\\DefaultIcon", nullptr, icon);
    RegSetString(base + L"\\shell\\open", nullptr, L"열기(&O)");
    RegSetString(base + L"\\shell\\open", L"Icon", icon);
    RegSetString(base + L"\\shell\\open\\command", nullptr, cmd);
    std::wstring app = L"Software\\Classes\\Applications\\EasyPlayer.exe";
    RegSetString(app, L"FriendlyAppName", L"EasyPlayer");
    RegSetString(app + L"\\DefaultIcon", nullptr, icon);
    RegSetString(app + L"\\shell\\open\\command", nullptr, cmd);
}
// Capabilities + RegisteredApplications + App Paths shell. Only
// kept while at least one extension is registered; the per-
// extension FileAssociations values are written by the callers.
static void RefreshRegisteredApplication() {
    HKEY h = nullptr;
    DWORD values = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\EasyPlayer\\Capabilities\\FileAssociations",
                      0, KEY_READ, &h) == ERROR_SUCCESS) {
        RegQueryInfoKeyW(h, nullptr, nullptr, nullptr, nullptr, nullptr,
                         nullptr, &values, nullptr, nullptr, nullptr,
                         nullptr);
        RegCloseKey(h);
    }
    if (values > 0) {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring cap = L"Software\\EasyPlayer\\Capabilities";
        RegSetString(cap, L"ApplicationName", L"EasyPlayer");
        RegSetString(cap, L"ApplicationDescription",
                     L"EasyPlayer 미디어 플레이어");
        RegSetString(cap, L"ApplicationIcon",
                     L"\"" + std::wstring(exe) + L"\",0");
        RegSetString(L"Software\\RegisteredApplications", L"EasyPlayer",
                     cap);
        std::wstring appPaths =
            L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths"
            L"\\EasyPlayer.exe";
        RegSetString(appPaths, nullptr, exe);
        RegSetString(appPaths, L"Path", ExeDir());
    } else {
        RegDeleteValueIn(L"Software\\RegisteredApplications",
                         L"EasyPlayer");
        RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\EasyPlayer");
        RegDeleteTreeW(HKEY_CURRENT_USER,
                       L"Software\\Microsoft\\Windows\\CurrentVersion"
                       L"\\App Paths\\EasyPlayer.exe");
    }
}
// Write Capabilities FileAssociations for the checked extensions
// (used by 확인/적용 via ApplyAssocCategory and by the Windows
// 기본 앱 설정 button so the app appears on that page). Does not
// change any default by itself.
static void RegisterAssocCapabilities(const bool* videoChecked,
                                      const bool* audioChecked) {
    auto apply = [](const wchar_t* const* exts, int count,
                    const bool* checked, const wchar_t* progId) {
        for (int i = 0; i < count; i++) {
            if (checked[i]) {
                WriteProgId(progId,
                            progId == kVideoProgId ? L"EasyPlayer 동영상"
                                                   : L"EasyPlayer 음악");
                RegSetString(
                    L"Software\\EasyPlayer\\Capabilities\\FileAssociations",
                    exts[i], progId);
            } else {
                RegDeleteValueIn(
                    L"Software\\EasyPlayer\\Capabilities\\FileAssociations",
                    exts[i]);
            }
        }
    };
    apply(kVideoExts, kVideoExtCount, videoChecked, kVideoProgId);
    apply(kAudioExts, kAudioExtCount, audioChecked, kAudioProgId);
    RefreshRegisteredApplication();
}
// Apply one category: checked[i] for exts[i]. Checked extensions
// become EasyPlayer defaults (UserChoice + Hash); unchecked ones
// lose only EasyPlayer's own entries. Returns how many checked.
static int ApplyAssocCategory(const wchar_t* const* exts, int count,
                              const bool* checked, const wchar_t* progId,
                              const wchar_t* friendly) {
    int registered = 0;
    for (int i = 0; i < count; i++) if (checked[i]) registered++;
    if (registered > 0) WriteProgId(progId, friendly);
    for (int i = 0; i < count; i++) {
        std::wstring classesKey =
            std::wstring(L"Software\\Classes\\") + exts[i];
        std::wstring fileExtsKey =
            std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion"
                         L"\\Explorer\\FileExts\\") +
            exts[i];
        if (checked[i]) {
            RegSetString(classesKey + L"\\OpenWithProgids", progId, L"");
            // Explorer FileExts OpenWithProgids (REG_NONE, EasyZip).
            HKEY h = nullptr;
            if (RegCreateKeyExW(HKEY_CURRENT_USER,
                                (fileExtsKey + L"\\OpenWithProgids").c_str(),
                                0, nullptr, 0, KEY_SET_VALUE, nullptr, &h,
                                nullptr) == ERROR_SUCCESS) {
                RegSetValueExW(h, progId, 0, REG_NONE, nullptr, 0);
                RegCloseKey(h);
            }
            RegSetString(classesKey + L"\\OpenWithList\\EasyPlayer.exe",
                         nullptr, L"");
            RegSetString(L"Software\\Classes\\Applications\\EasyPlayer.exe"
                         L"\\SupportedTypes",
                         exts[i], L"");
            RegSetString(
                L"Software\\EasyPlayer\\Capabilities\\FileAssociations",
                exts[i], progId);
            // The actual Windows 11 default.
            SetUserChoice(exts[i], progId);
        } else {
            RegDeleteValueIn(classesKey + L"\\OpenWithProgids", progId);
            RegDeleteValueIn(fileExtsKey + L"\\OpenWithProgids", progId);
            RegDeleteTreeW(HKEY_CURRENT_USER,
                           (classesKey + L"\\OpenWithList\\EasyPlayer.exe")
                               .c_str());
            const wchar_t* other = (progId == kVideoProgId) ? kAudioProgId
                                                            : kVideoProgId;
            if (!IsAssocRegistered(exts[i], other) &&
                !IsAssocDefault(exts[i], other))
                RegDeleteValueIn(L"Software\\Classes\\Applications"
                                 L"\\EasyPlayer.exe\\SupportedTypes",
                                 exts[i]);
            // Only drop the Capabilities entry when it points at
            // this category's ProgID (the other category may own
            // the same extension in future lists).
            std::wstring capProgId;
            if (ReadRegString(
                    L"Software\\EasyPlayer\\Capabilities\\FileAssociations",
                    exts[i], capProgId) &&
                capProgId == progId)
                RegDeleteValueIn(
                    L"Software\\EasyPlayer\\Capabilities\\FileAssociations",
                    exts[i]);
            DeleteUserChoiceIfOurs(exts[i], progId);
        }
    }
    if (registered == 0)
        RegDeleteTreeW(HKEY_CURRENT_USER,
                       (std::wstring(L"Software\\Classes\\") + progId).c_str());
    RefreshRegisteredApplication();
    return registered;
}
// Settings 확인/적용: apply both tabs at once.
static void ApplyFileAssocSelection(const bool* videoChecked,
                                    const bool* audioChecked) {
    int v = ApplyAssocCategory(kVideoExts, kVideoExtCount, videoChecked,
                               kVideoProgId, L"EasyPlayer 동영상");
    int a = ApplyAssocCategory(kAudioExts, kAudioExtCount, audioChecked,
                               kAudioProgId, L"EasyPlayer 음악");
    if (v + a == 0)
        RegDeleteTreeW(HKEY_CURRENT_USER,
                       L"Software\\Classes\\Applications\\EasyPlayer.exe");
    g_set.fileAssoc = (v + a > 0) ? 1 : 0;
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}
static int CountAssocRegistered() {
    int n = 0;
    for (auto e : kVideoExts)
        if (IsAssocRegistered(e, kVideoProgId) ||
            IsAssocDefault(e, kVideoProgId))
            n++;
    for (auto e : kAudioExts)
        if (IsAssocRegistered(e, kAudioProgId) ||
            IsAssocDefault(e, kAudioProgId) ||
            // Legacy v2.0.x registered audio under the Video ProgID.
            IsAssocRegistered(e, kVideoProgId) ||
            IsAssocDefault(e, kVideoProgId))
            n++;
    return n;
}
// Startup: never add or remove registrations and never change a
// default. Only refresh our ProgID command/icon and Capabilities
// to the current exe path when the user already registered
// something (the install folder may have moved in an update).
static void RefreshFileAssocOnStartup() {
    bool videoChecked[18] = {};
    bool audioChecked[10] = {};
    bool any = false;
    for (int i = 0; i < kVideoExtCount; i++) {
        videoChecked[i] = IsAssocRegistered(kVideoExts[i], kVideoProgId) ||
                          IsAssocDefault(kVideoExts[i], kVideoProgId);
        any |= videoChecked[i];
    }
    for (int i = 0; i < kAudioExtCount; i++) {
        audioChecked[i] = IsAssocRegistered(kAudioExts[i], kAudioProgId) ||
                          IsAssocDefault(kAudioExts[i], kAudioProgId) ||
                          IsAssocRegistered(kAudioExts[i], kVideoProgId) ||
                          IsAssocDefault(kAudioExts[i], kVideoProgId);
        any |= audioChecked[i];
    }
    if (any) RegisterAssocCapabilities(videoChecked, audioChecked);
}
// --unregister (uninstall): remove only our own entries, all of them.
static void UnregisterFileAssoc() {
    bool noneV[64] = {};
    bool noneA[64] = {};
    ApplyAssocCategory(kVideoExts, kVideoExtCount, noneV, kVideoProgId,
                       L"EasyPlayer 동영상");
    ApplyAssocCategory(kAudioExts, kAudioExtCount, noneA, kAudioProgId,
                       L"EasyPlayer 음악");
    // Legacy: audio extensions under the Video ProgID.
    for (auto e : kAudioExts) {
        RegDeleteValueIn(std::wstring(L"Software\\Classes\\") + e +
                             L"\\OpenWithProgids",
                         kVideoProgId);
        DeleteUserChoiceIfOurs(e, kVideoProgId);
    }
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\EasyPlayer.Video");
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\EasyPlayer.Audio");
    RegDeleteTreeW(HKEY_CURRENT_USER,
                   L"Software\\Classes\\Applications\\EasyPlayer.exe");
    RefreshRegisteredApplication();
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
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
            if (g_set.updateAuto) StartUpdateCheck();
            for (int i = 0; i < 1800 && g_running; i++) Sleep(1000);
        }
    }).detach();
}

// ---------- playback / sync ----------
std::atomic<bool> g_pendingStart{false};
static long long g_pendingStartMs = 0;
static long long g_lastCorrectionMs = 0;
static long long g_lastSeekMs = 0;
// After a caption language/translate pref change, the audio page is
// reloaded so recognition restarts in the new language (the caption
// toggle itself never reloads anything). Due time (ms), 0 = none.
static long long g_captionRestartDueMs = 0;
// Sound always comes from the player (v2.0.30): mpv is never muted
// for routing. The caption toggle does not affect sound at all.
static bool MpvMuted() { return false; }
static bool EnsureChromeForCaptions();  // defined in the caption section
static void RefreshPlaylistUi();  // fwd
static void RefreshUi();          // fwd
static void SeekTo(double pos);   // fwd
static void SetStatusNote(const std::wstring& note);  // fwd (menus)

// pos is the video (mpv) position. The Chrome audio starts earlier by
// the audio delay so the heard audio (and captions) lag the video by
// exactly that much; native audio gets the same via mpv audio-delay.
static double ChromePosFor(double videoPos) {
    return std::max(0.0, videoPos - g_set.audioDelayMs / 1000.0);
}
static void SendLoadCmd(double pos, bool playing) {
    // Feed the stream to Chrome when it is running. With captions off
    // and Chrome never launched this broadcast simply has no clients;
    // playback and native sound do not depend on it.
    char j[256];
    snprintf(j, sizeof j, "{\"cmd\":\"load\",\"pos\":%.3f,\"playing\":%s,\"volume\":%.3f,\"muted\":%s,\"rate\":%.3f}",
             ChromePosFor(pos), playing ? "true" : "false",
             ChromeAudioVolume(),
             ChromeMuted() ? "true" : "false", g_rate);
    BroadcastCmd(j);
}

static bool ApplyAudioDevice();  // defined below ApplyMpvSettings

// 영상/자막/소리 settings -> mpv properties. Called at startup, on file
// load (some props reset per file), and when settings are confirmed.
static void ApplyMpvSettings() {
    if (!g_mpv.h) return;
    char b[64];
    // 화면 비율
    switch (g_set.aspectMode) {
    case 1: g_mpv.SetProp("keepaspect", "yes");
            g_mpv.SetProp("video-aspect-override", "16:9"); break;
    case 2: g_mpv.SetProp("keepaspect", "yes");
            g_mpv.SetProp("video-aspect-override", "4:3"); break;
    case 3: g_mpv.SetProp("keepaspect", "no");   // 꽉 채우기 (stretch)
            g_mpv.SetProp("video-aspect-override", "-1"); break;
    default: g_mpv.SetProp("keepaspect", "yes");
             g_mpv.SetProp("video-aspect-override", "-1"); break;
    }
    snprintf(b, sizeof b, "%d", g_set.rotation);
    g_mpv.SetProp("video-rotate", b);
    snprintf(b, sizeof b, "%d", g_set.brightness);
    g_mpv.SetProp("brightness", b);
    snprintf(b, sizeof b, "%d", g_set.contrast);
    g_mpv.SetProp("contrast", b);
    snprintf(b, sizeof b, "%d", g_set.saturation);
    g_mpv.SetProp("saturation", b);
    snprintf(b, sizeof b, "%d", g_set.gamma);
    g_mpv.SetProp("gamma", b);
    {
        std::string vf;
        if (g_set.flipH) vf += "hflip";
        if (g_set.flipV) vf += (vf.empty() ? "" : ",") + std::string("vflip");
        g_mpv.SetProp("vf", vf);
    }
    g_mpv.SetProp("deinterlace", g_set.deinterlace ? "yes" : "no");
    static const char* kTone[] = {"auto", "clip", "mobius", "hable",
                                  "reinhard"};
    g_mpv.SetProp("tone-mapping",
                  kTone[std::clamp(g_set.toneMapping, 0, 4)]);
    {
        std::string chain = AudioFilterChain(false);
        g_mpv.SetProp("af", chain.empty() ? "" : "lavfi=[" + chain + "]");
    }
    // 내장 자막 스타일/지연
    snprintf(b, sizeof b, "%d", g_set.subFontSize);
    g_mpv.SetProp("sub-font-size", b);
    snprintf(b, sizeof b, "%d", g_set.subPos);
    g_mpv.SetProp("sub-pos", b);
    g_mpv.SetProp("sub-color",
                  kSubColors[std::clamp(g_set.subColor, 0, 3)].hex);
    // Subtitle background box (v2.0.36): background-box draws the
    // back color behind the glyphs; off keeps the classic outline.
    g_mpv.SetProp("sub-border-style",
                  g_set.subBackOn ? "background-box"
                                  : "outline-and-shadow");
    g_mpv.SetProp("sub-back-color",
                  SubBackColorValue(g_set.subBackColor,
                                    g_set.subBackOpacity));
    snprintf(b, sizeof b, "%.3f", g_set.subDelayMs / 1000.0);
    g_mpv.SetProp("sub-delay", b);
    // 오디오 지연 (네이티브 소리; 크롬 쪽은 ChromePosFor/동기화가 맞춤)
    snprintf(b, sizeof b, "%.3f", g_set.audioDelayMs / 1000.0);
    g_mpv.SetProp("audio-delay", b);
    // 오디오 출력장치 (only re-set when the effective device
    // actually changes, so file loads do not restart the AO).
    ApplyAudioDevice();
}

// ---------- 오디오 출력장치 (v2.0.32, user) ----------
// libmpv exposes the system output devices as the
// "audio-device-list" property (node array of {name, description})
// and takes the choice as the "audio-device" property; setting it
// during playback reinitializes the audio output on the new device
// (measured on the shipped DLL: auto + wasapi/{guid} entries with
// real device names, e.g. "LG ULTRAWIDE(NVIDIA High Definition
// Audio)"). The "openal" pseudo-device is hidden: the list is the
// system devices only. "auto" follows the Windows default device;
// its label shows that device's real name + 기본 표시 (never a bare
// ambiguous "기본", user rule). A pinned device that disappears
// falls back to the system default and is shown as disconnected;
// if it comes back, playback returns to it.
struct AudioDevice {
    std::string name;       // mpv audio-device value
    std::wstring desc;      // real device name
    std::wstring label;     // desc + 기본/연결 상태 표시
    bool isDefault = false; // current Windows default endpoint
    bool missing = false;   // saved device, not currently present
};
// Windows default render endpoint id, lowercased
// ("{0.0.0.00000000}.{guid}"); the {guid} part is the same GUID
// mpv uses in "wasapi/{guid}", which is how the default device in
// mpv's list is identified. Empty when it cannot be determined.
static std::wstring DefaultAudioEndpointIdLower() {
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool needUninit = SUCCEEDED(hrInit);
    if (FAILED(hrInit) && hrInit != RPC_E_CHANGED_MODE) return L"";
    std::wstring out;
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                   CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator),
                                   (void**)&en)) && en) {
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole,
                                                  &dev)) && dev) {
            LPWSTR id = nullptr;
            if (SUCCEEDED(dev->GetId(&id)) && id) {
                out = LowerW(id);
                CoTaskMemFree(id);
            }
            dev->Release();
        }
        en->Release();
    }
    if (needUninit) CoUninitialize();
    return out;
}
static std::vector<AudioDevice> ListAudioDevices() {
    std::vector<AudioDevice> raw;
    if (g_mpv.h && g_mpv.free_node_contents) {
        mpv_node node{};
        if (g_mpv.get_prop(g_mpv.h, "audio-device-list",
                           MPV_FORMAT_NODE, &node) >= 0) {
            if (node.format == MPV_FORMAT_NODE_ARRAY && node.u.list) {
                for (int i = 0; i < node.u.list->num; i++) {
                    const mpv_node& e = node.u.list->values[i];
                    if (e.format != MPV_FORMAT_NODE_MAP || !e.u.list)
                        continue;
                    AudioDevice d;
                    for (int j = 0; j < e.u.list->num; j++) {
                        const char* key = e.u.list->keys
                                              ? e.u.list->keys[j]
                                              : nullptr;
                        const mpv_node& v = e.u.list->values[j];
                        if (!key || v.format != MPV_FORMAT_STRING ||
                            !v.u.string)
                            continue;
                        if (strcmp(key, "name") == 0) d.name = v.u.string;
                        else if (strcmp(key, "description") == 0)
                            d.desc = Utf8ToWide(v.u.string);
                    }
                    if (d.name == "auto" ||
                        d.name.rfind("wasapi/", 0) == 0)
                        raw.push_back(d);
                }
            }
            g_mpv.free_node_contents(&node);
        }
    }
    // auto first, always present even if enumeration failed.
    std::vector<AudioDevice> out;
    AudioDevice autoDev;
    autoDev.name = "auto";
    for (auto& d : raw)
        if (d.name != "auto") out.push_back(d);
    std::wstring defId = DefaultAudioEndpointIdLower();
    std::wstring defGuid;
    size_t dot = defId.rfind(L".{");
    if (dot != std::wstring::npos) defGuid = defId.substr(dot + 1);
    std::wstring defDesc;
    for (auto& d : out) {
        if (!defGuid.empty() &&
            LowerW(Utf8ToWide(d.name)).find(defGuid) !=
                std::wstring::npos) {
            d.isDefault = true;
            defDesc = d.desc;
        }
        d.label = d.desc.empty() ? Utf8ToWide(d.name) : d.desc;
        if (d.isDefault) d.label += L" (현재 기본 장치)";
    }
    autoDev.desc = defDesc;
    autoDev.label = defDesc.empty()
                        ? L"시스템 기본 장치"
                        : defDesc + L" (시스템 기본 장치)";
    out.insert(out.begin(), autoDev);
    return out;
}
// List for menu/settings: the saved device is appended as a
// disconnected entry when it is not currently present, so the
// fallback state is visible instead of silently showing another
// device as selected.
static std::vector<AudioDevice> ListAudioDevicesForUi() {
    std::vector<AudioDevice> list = ListAudioDevices();
    if (g_set.audioDevice != "auto") {
        bool present = false;
        for (auto& d : list)
            if (d.name == g_set.audioDevice) present = true;
        if (!present) {
            AudioDevice d;
            d.name = g_set.audioDevice;
            d.desc = g_set.audioDeviceLabel;
            d.missing = true;
            d.label = (d.desc.empty() ? Utf8ToWide(d.name) : d.desc) +
                      L" (연결 안 됨 — 기본 장치로 재생 중)";
            list.push_back(d);
        }
    }
    return list;
}
static std::string g_appliedAudioDevice;  // effective mpv value
static bool g_audioDeviceMissing = false;
static bool g_audioFallbackNoted = false;
// Apply the saved choice to mpv. Returns false when the saved
// device is missing and playback fell back to the system default.
static bool ApplyAudioDevice() {
    if (!g_mpv.h) return g_set.audioDevice == "auto";
    std::vector<AudioDevice> list = ListAudioDevices();
    bool present = g_set.audioDevice == "auto";
    for (auto& d : list)
        if (d.name == g_set.audioDevice) present = true;
    std::string effective = present ? g_set.audioDevice : "auto";
    if (effective != g_appliedAudioDevice) {
        if (g_mpv.SetPropRet("audio-device", effective) >= 0)
            g_appliedAudioDevice = effective;
    }
    g_audioDeviceMissing = !present;
    if (!present && !g_audioFallbackNoted) {
        g_audioFallbackNoted = true;
        SetStatusNote(L"오디오 출력장치 " +
                      (g_set.audioDeviceLabel.empty()
                           ? Utf8ToWide(g_set.audioDevice)
                           : g_set.audioDeviceLabel) +
                      L"이(가) 연결되어 있지 않아 시스템 기본 "
                      L"장치로 재생합니다.");
    } else if (present) {
        g_audioFallbackNoted = false;
    }
    return present;
}
// Hot-plug watch (main timer, 5s): only while a specific device is
// pinned. Disappearing falls back to the default (ApplyAudioDevice
// notes it); reappearing returns playback to the pinned device.
static void CheckAudioDeviceHotplug() {
    if (g_set.audioDevice == "auto" || !g_mpv.h) return;
    bool wasMissing = g_audioDeviceMissing;
    bool present = ApplyAudioDevice();
    if (wasMissing && present)
        SetStatusNote(L"오디오 출력장치 " +
                      (g_set.audioDeviceLabel.empty()
                           ? Utf8ToWide(g_set.audioDevice)
                           : g_set.audioDeviceLabel) +
                      L"이(가) 다시 연결되어 그 장치로 재생합니다.");
}
static void SelectAudioDevice(const AudioDevice& d) {
    g_set.audioDevice = d.name;
    g_set.audioDeviceLabel = d.desc;
    SaveSettings();
    ApplyAudioDevice();
    SetStatusNote(L"오디오 출력장치: " + d.label);
}

// Same-folder same-name subtitle file (movie.smi, movie.ko.smi, ...).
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
            // SMI is the default subtitle format (user): on a tie it
            // wins over SRT so a generated .smi is picked first.
            int extBonus = ext == L".smi" ? 2 : (ext == L".srt" ? 1 : 0);
            if (base == stem) score = 100 + extBonus;
            else if (base.size() > stem.size() + 1 &&
                     base.compare(0, stem.size(), stem) == 0 &&
                     base[stem.size()] == L'.') {
                std::wstring suffix = base.substr(stem.size() + 1);
                score = ((suffix == L"ko" || suffix == L"kor" ||
                          suffix == L"korean")
                             ? 90
                             : 50) +
                        extBonus;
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
        t.externalFilename = g_mpv.GetString(p + "external-filename");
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
        g_mpv.SetProp("secondary-sid", "no");  // 이중 자막도 같이 끔
        return;
    }
    std::wstring file;
    { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; }
    if (g_set.subAutoLoad && !g_externalSubAdded && !file.empty()) {
        std::wstring sub = FindSameNameSubtitle(file);
        if (!sub.empty()) {
            g_mpv.Cmd({"sub-add", WideToUtf8(sub), "select"});
            g_externalSubAdded = true;
            RefreshTracks();
            return;
        }
    }
    // Embedded track. With auto-load off an already-added external
    // subtitle must not stay selected.
    for (auto& t : g_tracks) {
        if (t.type == "sub" && (g_set.subAutoLoad || !t.external)) {
            g_mpv.SetProp("sid", std::to_string(t.id));
            return;
        }
    }
    g_mpv.SetProp("sid", "no");
}

static void SaveCurrentPosition() {
    std::wstring file;
    bool hasFile;
    { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; hasFile = g_st.hasFile; }
    if (!hasFile || file.empty()) return;
    double pos = g_mpv.GetDouble("time-pos", 0);
    double dur = g_mpv.GetDouble("duration", 0);
    if (pos > 0) {
        g_set.lastFile = file;
        g_set.lastPos = pos;
        g_set.lastDur = dur;
        if (g_set.resumePos) StoreResumePos(file, pos, dur);
    }
}
static void LoadFileAt(int index) {
    if (index < 0 || index >= (int)g_playlist.size()) return;
    SaveCurrentPosition();  // 이어보기: remember where the old file stopped
    g_playIndex = index;
    std::wstring path = g_playlist[index];
    double startPos = g_set.resumePos ? SavedResumePos(path) : 0;
    if (g_pendingStartPos >= 0) {  // bookmark jump wins over resume
        startPos = g_pendingStartPos;
        g_pendingStartPos = -1;
    }
    g_abA = g_abB = -1;  // A-B loop belongs to the old file
    g_set.lastFile = path;
    AddRecentFile(path);
    SaveSettings();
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
    g_mpv.SetProp("mute", MpvMuted() ? "yes" : "no");
    char vb[64];
    snprintf(vb, sizeof vb, "%.1f", g_set.muted ? 0.0 : g_set.volume * 100.0);
    g_mpv.SetProp("volume", vb);
    char rb[64];
    snprintf(rb, sizeof rb, "%.3f", g_rate);
    g_mpv.SetProp("speed", rb);
    ApplyMpvSettings();
    // Chrome only exists while captions are on (v2.0.30). Captions
    // off: never launch it for playback; mpv starts right away with
    // native sound. Captions on: launch now if needed (e.g. Chrome
    // died) and keep the handshake so captions start in sync.
    bool chromeReady = g_set.captionOn && EnsureChromeForCaptions();
    SendLoadCmd(startPos, true);
    // Ghost-hidden window is "visible" to Chrome from the start, so
    // Live Caption attaches without ever showing the window. Just make
    // sure the ghost attributes are still in place.
    EnsureChromeGhost();
    if (chromeReady) {
        g_pendingStart = true;
        g_pendingStartMs = NowMs();
        g_pendingChromeStartPos = startPos;
    } else {
        // No Chrome handshake: seek + play immediately (native sound).
        g_pendingStart = false;
        g_pendingChromeStartPos = -1;
        if (startPos > 0) {
            char sb[64];
            snprintf(sb, sizeof sb, "%.3f", startPos);
            g_mpv.Cmd({"seek", sb, "absolute"});
        }
        g_mpv.SetProp("pause", "no");
    }
    g_captionRestartDueMs = 0;  // this load supersedes a pending reload
    g_lastCorrectionMs = NowMs();
    g_pendingSubApply = true;
    g_pendingSubMs = NowMs();
    if (g_main) {
        SetWindowTextW(g_main, (std::wstring(kAppName) + L" - " + BaseName(path)).c_str());
    }
    RefreshPlaylistUi();
}
static bool IsPlaylistFile(const std::wstring& path) {
    std::wstring e = FileExtLower(path);
    return e == L".m3u8" || e == L".m3u";
}
// Parse .m3u8/.m3u: one path per line, # lines are comments, relative
// paths resolve against the playlist folder. Missing files are kept
// out so playback does not stall on them.
static std::vector<std::wstring> ParsePlaylistFile(const std::wstring& path) {
    std::vector<std::wstring> out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    std::string s;
    char buf[65536];
    DWORD got = 0;
    while (s.size() < 4 * 1024 * 1024 &&
           ReadFile(f, buf, sizeof buf, &got, nullptr) && got > 0)
        s.append(buf, got);
    CloseHandle(f);
    if (s.size() >= 3 && (unsigned char)s[0] == 0xEF &&
        (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
        s.erase(0, 3);
    std::wstring dir = DirName(path);
    size_t pos = 0;
    while (pos < s.size()) {
        size_t eol = s.find('\n', pos);
        std::string line = s.substr(
            pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? s.size() : eol + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::wstring p = Utf8ToWide(line);
        if (IsUrlPath(p)) { out.push_back(p); continue; }
        if (p.size() < 2 || p[1] != L':')  // relative (incl. \\server kept)
            if (!(p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\'))
                p = dir + L"\\" + p;
        if (IsMediaFile(p) && FileExists(p)) out.push_back(p);
        if (out.size() >= 2000) break;
    }
    return out;
}
static bool SavePlaylistTo(const std::wstring& path) {
    std::string s = "#EXTM3U\n";
    for (auto& f : g_playlist) s += WideToUtf8(f) + "\n";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr) &&
              w == s.size();
    CloseHandle(h);
    return ok;
}
static void LoadFiles(const std::vector<std::wstring>& files) {
    if (files.empty()) return;
    // A single .m3u8/.m3u opens as a playlist, not as media.
    if (files.size() == 1 && IsPlaylistFile(files[0])) {
        auto list = ParsePlaylistFile(files[0]);
        if (list.empty()) {
            SetStatusNote(L"재생목록 파일에 재생할 파일이 없습니다: " +
                          BaseName(files[0]));
            return;
        }
        g_playlist = list;
        LoadFileAt(0);
        SetStatusNote(L"재생목록 불러오기: " + std::to_wstring(list.size()) +
                      L"개");
        return;
    }
    g_playlist = files;
    LoadFileAt(0);
}
// Sort the playlist by file name (natural order), keeping the current
// file current. Returns false when there is nothing to sort.
static bool SortPlaylist(bool reverse) {
    if (g_playlist.size() < 2) return false;
    std::wstring cur = (g_playIndex >= 0 &&
                        g_playIndex < (int)g_playlist.size())
                           ? g_playlist[g_playIndex] : L"";
    std::stable_sort(g_playlist.begin(), g_playlist.end(),
                     [&](const std::wstring& a, const std::wstring& b) {
                         int c = StrCmpLogicalW(BaseName(a).c_str(),
                                                BaseName(b).c_str());
                         if (c == 0) c = a.compare(b);
                         return reverse ? c > 0 : c < 0;
                     });
    if (!cur.empty())
        for (size_t i = 0; i < g_playlist.size(); i++)
            if (g_playlist[i] == cur) { g_playIndex = (int)i; break; }
    RefreshPlaylistUi();
    return true;
}

static void TogglePlay() {
    bool hasFile;
    { std::lock_guard<std::mutex> lk(g_st.mu); hasFile = g_st.hasFile; }
    if (!hasFile) return;
    if (g_mpv.GetFlag("eof-reached", false)) {
        SeekTo(0);
        g_mpv.SetProp("pause", "no");
        BroadcastCmd("{\"cmd\":\"play\",\"pos\":0}");
        return;
    }
    bool paused = g_mpv.GetFlag("pause", false);
    if (paused) g_eofHandled = false;  // playing again after 정지
    g_mpv.SetProp("pause", paused ? "no" : "yes");
    if (paused) {
        char j[128];
        snprintf(j, sizeof j, "{\"cmd\":\"play\",\"pos\":%.3f}",
                 ChromePosFor(g_mpv.GetDouble("time-pos", 0)));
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
    {
        char j[128];
        snprintf(j, sizeof j, "{\"cmd\":\"seek\",\"pos\":%.3f}",
                 ChromePosFor(pos));
        BroadcastCmd(j);
    }
    g_lastSeekMs = NowMs();
    g_lastCorrectionMs = NowMs();
    g_eofHandled = false;
}
static void SeekRel(double delta) {
    SeekTo(g_mpv.GetDouble("time-pos", 0) + delta);
}
static void SetRate(double rate) {
    g_rate = rate;
    // Menu/button rate changes are also the settings default rate, so
    // the 재생 tab and the next launch show the same value.
    g_set.defaultRate = rate;
    SaveSettings();
    char b[64];
    snprintf(b, sizeof b, "%.3f", rate);
    g_mpv.SetProp("speed", b);
    char j[128];
    snprintf(j, sizeof j, "{\"cmd\":\"rate\",\"rate\":%.3f}", rate);
    BroadcastCmd(j);
    g_lastCorrectionMs = NowMs();
}
// ---------- v2.0.14 playback core (A-B/frame/rate/chapter/bookmark) ----------
static bool HasFileState() {
    std::lock_guard<std::mutex> lk(g_st.mu);
    return g_st.hasFile;
}
static std::wstring ClockText(double sec) {
    return Utf8ToWide(FmtTime(sec));
}
static void SetAbPoint(bool isB) {
    if (!HasFileState()) return;
    double pos = g_mpv.GetDouble("time-pos", 0);
    if (!isB) {
        g_abA = pos;
        if (g_abB >= 0 && g_abB <= g_abA + 0.5) g_abB = -1;
        SetStatusNote(L"구간 반복 A 지점: " + ClockText(pos) +
                      L" (B 지점을 정하면 반복 시작)");
    } else {
        if (g_abA < 0) {
            SetStatusNote(L"먼저 A 지점을 정해주세요 (재생 메뉴 > 구간 반복)");
            return;
        }
        if (pos <= g_abA + 0.5) {
            SetStatusNote(L"B 지점은 A 지점보다 뒤여야 합니다");
            return;
        }
        g_abB = pos;
        SetStatusNote(L"구간 반복 중: " + ClockText(g_abA) + L" ~ " +
                      ClockText(g_abB) + L" (해제는 재생 메뉴)");
        SeekTo(g_abA);
    }
    if (g_main) RefreshUi();
}
static void ClearAbLoop() {
    g_abA = g_abB = -1;
    SetStatusNote(L"구간 반복 해제");
    if (g_main) RefreshUi();
}
static void FrameStep(int dir) {
    if (!HasFileState()) return;
    g_mpv.SetProp("pause", "yes");
    BroadcastCmd("{\"cmd\":\"pause\"}");
    g_mpv.Cmd({dir > 0 ? "frame-step" : "frame-back-step"});
    g_pendingChromeSyncMs = NowMs() + 400;
    SetStatusNote(dir > 0 ? L"한 프레임 앞으로 (,/. 키)"
                          : L"한 프레임 뒤로 (,/. 키)");
    if (g_main) RefreshUi();
}
static void AdjustRate(double delta) {
    double r = ClampRate(g_rate + delta);
    SetRate(r);
    wchar_t note[64];
    swprintf(note, 64, L"배속 %.2gx ([ ] 키로 0.1씩)", r);
    SetStatusNote(note);
    if (g_main) RefreshUi();
}
static std::vector<Chapter> GetChapters() {
    std::vector<Chapter> out;
    int count = atoi(g_mpv.GetString("chapter-list/count").c_str());
    for (int i = 0; i < count && i < 200; i++) {
        std::string p = "chapter-list/" + std::to_string(i) + "/";
        Chapter c;
        c.time = atof(g_mpv.GetString(p + "time").c_str());
        c.title = Utf8ToWide(g_mpv.GetString(p + "title"));
        if (c.title.empty())
            c.title = L"챕터 " + std::to_wstring(i + 1);
        out.push_back(c);
    }
    return out;
}
static void GoChapter(int index) {
    auto chs = GetChapters();
    if (index < 0 || index >= (int)chs.size()) return;
    SeekTo(chs[index].time + 0.01);
    SetStatusNote(L"챕터: " + chs[index].title + L" (" +
                  ClockText(chs[index].time) + L")");
}
static void GoChapterRel(int delta) {
    auto chs = GetChapters();
    if (chs.empty()) {
        SetStatusNote(L"이 파일에는 챕터가 없습니다");
        return;
    }
    int cur = ChapterIndexAt(chs, g_mpv.GetDouble("time-pos", 0));
    int want = delta > 0 ? cur + 1 : cur - 1;
    // Going back within the first 3 seconds of a chapter goes to the
    // previous one; later it restarts the current chapter (player norm).
    if (delta < 0 && cur >= 0 &&
        g_mpv.GetDouble("time-pos", 0) - chs[cur].time > 3.0)
        want = cur;
    if (want < 0) want = 0;
    if (want >= (int)chs.size()) {
        SetStatusNote(L"마지막 챕터입니다");
        return;
    }
    GoChapter(want);
}
static void AddBookmark() {
    std::wstring file;
    { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; }
    if (file.empty() || !HasFileState()) return;
    double pos = g_mpv.GetDouble("time-pos", 0);
    auto& v = g_set.bookmarks;
    v.erase(std::remove_if(v.begin(), v.end(), [&](const ResumeEntry& e) {
                return e.path == file && std::fabs(e.pos - pos) < 1.0;
            }), v.end());
    v.insert(v.begin(), ResumeEntry{file, pos, 0});
    if (v.size() > 30) v.resize(30);
    SaveSettings();
    SetStatusNote(L"북마크 추가: " + BaseName(file) + L" " + ClockText(pos));
}
static void GoBookmark(int index) {
    if (index < 0 || index >= (int)g_set.bookmarks.size()) return;
    ResumeEntry b = g_set.bookmarks[index];
    std::wstring file;
    { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; }
    if (!FileExists(b.path)) {
        SetStatusNote(L"북마크 파일이 없습니다: " + b.path);
        return;
    }
    if (file == b.path && HasFileState()) {
        SeekTo(b.pos);
    } else {
        g_pendingStartPos = b.pos;
        LoadFiles({b.path});
    }
    SetStatusNote(L"북마크 이동: " + BaseName(b.path) + L" " + ClockText(b.pos));
}
static void DeleteCurrentFileBookmarks() {
    std::wstring file;
    { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; }
    auto& v = g_set.bookmarks;
    size_t before = v.size();
    v.erase(std::remove_if(v.begin(), v.end(),
                           [&](const ResumeEntry& e) { return e.path == file; }),
            v.end());
    SaveSettings();
    SetStatusNote(L"현재 파일 북마크 " +
                  std::to_wstring(before - v.size()) + L"개 삭제");
}
static void SubSeekLine(int dir) {
    if (!HasFileState()) return;
    if (!g_set.ccOn || g_mpv.GetString("sid") == "no" ||
        g_mpv.GetString("sid").empty()) {
        SetStatusNote(L"내장 자막이 켜져 있을 때만 대사 이동이 됩니다 (CC 버튼)");
        return;
    }
    g_mpv.Cmd({"sub-seek", std::to_string(dir)});
    g_pendingChromeSyncMs = NowMs() + 400;
    SetStatusNote(dir > 0 ? L"다음 대사" : L"이전 대사");
}
// Set the subtitle sync offset and apply it to mpv immediately
// (sub-delay), before any file save. Used by Z/X, menus and the
// subtitle editor sync buttons (v2.0.27).
static int SetSubDelayMs(int ms) {
    g_set.subDelayMs =
        std::clamp(ms, -kSubDelayLimitMs, kSubDelayLimitMs);
    SaveSettings();
    ApplyMpvSettings();
    return g_set.subDelayMs;
}
static void AdjustSubDelay(int deltaMs) {
    SetSubDelayMs(g_set.subDelayMs + deltaMs);
    wchar_t note[96];
    swprintf(note, 96, L"자막 지연 %+.2f초 (Z/X 키)", g_set.subDelayMs / 1000.0);
    SetStatusNote(note);
}
static void AdjustAudioDelay(int deltaMs) {
    g_set.audioDelayMs = std::clamp(g_set.audioDelayMs + deltaMs, -2000, 2000);
    SaveSettings();
    ApplyMpvSettings();
    // Chrome offset only applies on load/seek, so resync at the
    // current position right away.
    if (HasFileState()) SeekTo(g_mpv.GetDouble("time-pos", 0));
    wchar_t note[96];
    swprintf(note, 96, L"오디오 지연 %+dms (Shift+Z/X 키)", g_set.audioDelayMs);
    SetStatusNote(note);
}
static std::wstring HotkeyHelpText() {
    return
        L"Space\t재생 / 일시정지\n"
        L"← / →\t뒤로 / 앞으로 (설정 초만큼)\n"
        L"Shift+← / →\t이전 대사 / 다음 대사\n"
        L", / .\t한 프레임 뒤로 / 앞으로\n"
        L"[ / ]\t배속 0.1씩 느리게 / 빠르게\n"
        L"PgUp / PgDn\t이전 챕터 / 다음 챕터\n"
        L"Ctrl+1 / Ctrl+2\t구간 반복 A 지점 / B 지점\n"
        L"Ctrl+0\t구간 반복 해제\n"
        L"B\t현재 위치 북마크 추가\n"
        L"Z / X\t자막 지연 0.1초씩\n"
        L"Shift+Z / X\t오디오 지연 100ms씩\n"
        L"M\t음소거\n"
        L"T\t항상 위에 켜기/끄기\n"
        L"마우스 휠\t볼륨 (표시는 슬라이더로만)\n"
        L"우클릭 드래그\t제스처: ←→ 탐색, ↑↓ 볼륨 (영상 메뉴에서 끄기)\n"
        L"영상 화면 드래그\t창 이동 (전체화면/최대화 제외)\n"
        L"자막 편집기 줄 더블클릭\t영상을 그 자막 위치로 이동\n"
        L"Enter / F / F11 / 더블클릭\t전체화면 켜기/끄기\n"
        L"Esc\t전체화면 끄기\n"
        L"Ctrl+O / O\t파일 열기\n"
        L"Ctrl+U\tURL 열기\n"
        L"Esc\t미니 모드 끄기 (전체화면이 아닐 때)\n"
        L"우클릭\t메뉴 (열기/재생/영상/소리/자막/재생목록/스킨)\n"
        L"F1\t설정창 단축키 탭 (목록/바꾸기)\n\n"
        L"화면 클릭으로는 일시정지되지 않습니다. 재생/일시정지는 "
        L"스페이스바와 재생 버튼만 됩니다.";
}
static std::wstring FormatBytes(long long bytes) {
    wchar_t b[64];
    if (bytes >= 1024LL * 1024 * 1024)
        swprintf(b, 64, L"%.2f GB", bytes / 1073741824.0);
    else if (bytes >= 1024 * 1024)
        swprintf(b, 64, L"%.1f MB", bytes / 1048576.0);
    else if (bytes >= 1024)
        swprintf(b, 64, L"%.1f KB", bytes / 1024.0);
    else
        swprintf(b, 64, L"%lld B", bytes);
    return b;
}
static std::wstring FileInfoText() {
    std::wstring file;
    { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; }
    if (file.empty() || !HasFileState())
        return L"열린 파일이 없습니다. 먼저 파일을 열어주세요.";
    std::wstring s = L"파일: " + file + L"\n";
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fad)) {
        long long sz = ((long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        s += L"크기: " + FormatBytes(sz) + L"\n";
    }
    double dur = g_mpv.GetDouble("duration", 0);
    s += L"길이: " + ClockText(dur) + L"\n";
    std::string fmt = g_mpv.GetString("file-format");
    if (!fmt.empty()) s += L"형식: " + Utf8ToWide(fmt) + L"\n";
    RefreshTracks();
    for (auto& t : g_tracks) {
        if (t.type == "video") {
            s += L"영상: " + Utf8ToWide(t.codec);
            int w = (int)g_mpv.GetDouble("width", 0);
            int h = (int)g_mpv.GetDouble("height", 0);
            if (w > 0 && h > 0)
                s += L" " + std::to_wstring(w) + L"x" + std::to_wstring(h);
            double fps = g_mpv.GetDouble("container-fps", 0);
            if (fps > 0) {
                wchar_t b[32];
                swprintf(b, 32, L" %.3gfps", fps);
                s += b;
            }
            double br = g_mpv.GetDouble("video-bitrate", 0);
            if (br > 0) {
                wchar_t b[32];
                swprintf(b, 32, L" %.1fMbps", br / 1000000.0);
                s += b;
            }
            s += t.selected ? L" (재생 중)\n" : L"\n";
        }
    }
    for (auto& t : g_tracks)
        if (t.type == "audio")
            s += L"소리: " + TrackLabel(t) +
                 (t.selected ? L" (재생 중)\n" : L"\n");
    for (auto& t : g_tracks)
        if (t.type == "sub")
            s += L"자막: " + TrackLabel(t) +
                 (t.selected ? L" (재생 중)\n" : L"\n");
    auto chs = GetChapters();
    if (!chs.empty())
        s += L"챕터: " + std::to_wstring(chs.size()) + L"개\n";
    std::string title = g_mpv.GetString("metadata/by-key/title");
    if (!title.empty()) s += L"제목: " + Utf8ToWide(title) + L"\n";
    return s;
}
// Modeless text window (파일 정보): unowned, minimizable,
// copyable, never disables the player. One window per title; asking
// again updates the text and brings it forward.
struct TextWindow {
    HWND dlg = nullptr;
    HWND edit = nullptr;
    HFONT font = nullptr;
};
static TextWindow g_fileInfoWin;
static LRESULT CALLBACK TextWindowProc(HWND hwnd, UINT msg, WPARAM wp,
                                       LPARAM lp) {
    TextWindow* tw =
        (TextWindow*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    EP_DLG_CTLCOLOR_CASES
    case WM_COMMAND:
        if (LOWORD(wp) == IDCANCEL) DestroyWindow(hwnd);
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (tw) {
            if (tw->font) DeleteObject(tw->font);
            tw->font = nullptr;
            tw->dlg = nullptr;
            tw->edit = nullptr;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void ShowModelessText(TextWindow& tw, const wchar_t* title,
                             const std::wstring& text) {
    if (tw.dlg && IsWindow(tw.dlg)) {
        if (tw.edit) SetWindowTextW(tw.edit, text.c_str());
        ShowModelessWindow(tw.dlg);
        return;
    }
    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool registered = false;
    if (!registered) {
        registered = true;
        WNDCLASSW wc{};
        wc.lpfnWndProc = TextWindowProc;
        wc.hInstance = inst;
        wc.lpszClassName = L"EasyPlayerTextWindow";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = DialogBrush();
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        RegisterClassW(&wc);
    }
    const int cw = 560, ch = 520;
    int dpi = 96;
    HWND dlg = CreateClientDialog(L"EasyPlayerTextWindow", title, cw, ch,
                                  g_main, inst, &dpi, WS_MINIMIZEBOX,
                                  true);
    if (!dlg) {
        SetStatusNote(text.substr(0, text.find(L'\n')));
        return;
    }
    auto S = [dpi](int v) { return DpiScale(v, dpi); };
    tw.dlg = dlg;
    SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)&tw);
    tw.font = MakeDpiFont(dpi);
    std::wstring crlf;
    for (wchar_t c : text) {
        if (c == L'\n') crlf += L"\r\n";
        else if (c != L'\r') crlf += c;
    }
    tw.edit = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", crlf.c_str(),
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY |
            ES_AUTOVSCROLL,
        S(20), S(18), S(cw - 40), S(ch - 92), dlg, nullptr, inst, nullptr);
    HWND closeBtn = CreateWindowExW(
        0, L"BUTTON", L"닫기",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
        S(cw - 124), S(ch - 56), S(104), S(34), dlg,
        (HMENU)(intptr_t)IDCANCEL, inst,
        nullptr);
    if (tw.font) {
        SendMessageW(tw.edit, WM_SETFONT, (WPARAM)tw.font, TRUE);
        SendMessageW(closeBtn, WM_SETFONT, (WPARAM)tw.font, TRUE);
    }
    ShowWindow(dlg, SW_SHOWNOACTIVATE);
    UpdateWindow(dlg);
}
// Remappable letter hotkeys (v2.0.23): 음소거/항상 위에/북마크/
// 전체화면/파일 열기. Duplicates and fixed keys (Z/X/U) are rejected.
// v2.0.28 (user: "단축키 설정창은 설정창에 있어야지"): there is no
// separate hotkey window anymore. Changing keys lives in the
// settings window's 단축키 tab (see SettingsProc tab 9); F1 and any
// other entry point open that tab. Edits there are a draft applied
// on 확인 and discarded on 취소, like every other settings tab.
static int* HotkeyPtr(int action) {
    switch (action) {
    case 0: return &g_set.keyMute;
    case 1: return &g_set.keyTop;
    case 2: return &g_set.keyBookmark;
    case 3: return &g_set.keyFull;
    case 4: return &g_set.keyOpen;
    }
    return nullptr;
}
static const wchar_t* HotkeyActionName(int action) {
    static const wchar_t* names[] = {L"음소거", L"항상 위에", L"북마크 추가",
                                     L"전체화면", L"파일 열기"};
    return (action >= 0 && action < 5) ? names[action] : L"";
}
static bool TrySetHotkeyValue(int* keys, int action, int key) {
    if (!keys || action < 0 || action >= 5) return false;
    if (key < 'A' || key > 'Z') return false;
    if (key == 'Z' || key == 'X' || key == 'U') return false;  // fixed
    for (int i = 0; i < 5; i++)
        if (i != action && keys[i] == key) return false;
    keys[action] = key;
    return true;
}
static bool TrySetHotkey(int action, int key) {
    int keys[5];
    for (int i = 0; i < 5; i++) keys[i] = *HotkeyPtr(i);
    if (!TrySetHotkeyValue(keys, action, key)) return false;
    *HotkeyPtr(action) = key;
    return true;
}
static void OpenSettingsDialog(int initialTab = 0);  // fwd (settings, below)
// Settings 단축키 tab draft (initialised from g_set when the
// settings window opens; 확인 copies it into the applied settings).
static int g_hotkeyDraft[5] = {'M', 'T', 'B', 'F', 'O'};
static int g_hotkeyCapture = -1;  // action waiting for a key press
static void InitHotkeyDraft() {
    for (int i = 0; i < 5; i++) g_hotkeyDraft[i] = *HotkeyPtr(i);
    g_hotkeyCapture = -1;
}
static void RefreshHotkeyDraftList(HWND list) {
    if (!list) return;
    int sel = (int)SendMessageW(list, LB_GETCURSEL, 0, 0);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (int i = 0; i < 5; i++) {
        std::wstring label = std::wstring(HotkeyActionName(i)) + L"\t" +
                             std::wstring(1, (wchar_t)g_hotkeyDraft[i]);
        SendMessageW(list, LB_ADDSTRING, 0, (LPARAM)label.c_str());
    }
    SendMessageW(list, LB_SETCURSEL, sel >= 0 && sel < 5 ? sel : 0, 0);
}
static void ShowHotkeys() {
    // 단축키 tab of the settings window (v2.0.28); no separate window.
    OpenSettingsDialog(9);
}
static void ShowFileInfo() {
    ShowModelessText(g_fileInfoWin, L"파일 정보", FileInfoText());
}
static void ApplyVolume() {
    char b[64];
    snprintf(b, sizeof b, "%.1f", g_set.muted ? 0.0 : g_set.volume * 100.0);
    g_mpv.SetProp("volume", b);
    g_mpv.SetProp("mute", MpvMuted() ? "yes" : "no");
    char j[160];
    snprintf(j, sizeof j, "{\"cmd\":\"volume\",\"volume\":%.4f}",
             ChromeAudioVolume());
    BroadcastCmd(j);
    snprintf(j, sizeof j, "{\"cmd\":\"mute\",\"muted\":%s}",
             ChromeMuted() ? "true" : "false");
    BroadcastCmd(j);
}
// Caption toggle apply (see SetChromeCaption): hide/show the bubble
// window itself; the guard thread applies the same state to bubble
// windows created later (first caption, new file, Chrome restart).
// Turning captions ON launches Chrome first if it is not running
// (v2.0.30 lazy launch): the audio page then connects and is sent a
// load command at the current playback position. Turning OFF keeps
// Chrome running with the bubble hidden, so re-enabling is instant
// and cannot lose the bubble; a restart with captions saved off
// never launches Chrome. Sound is always native either way.
static void ApplyCaptionToggleState(bool prevCaptionOn) {
    (void)prevCaptionOn;
    if (g_set.captionOn && !EnsureChromeForCaptions())
        SetStatusNote(L"크롬을 시작하지 못해 실시간 자막을 받을 수 "
                      L"없습니다. 소리는 플레이어에서 나옵니다.");
    ApplyVolume();  // Chrome volume 0 <-> caption minimum (0.001)
    int acted = ApplyCaptionBubbleVisibility(true);
    CaptionToggleLog(std::string("caption toggle ") +
                     (g_set.captionOn ? "on: bubble shown" : "off: bubble hidden") +
                     " acted=" + std::to_string(acted));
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
            if (!known)
                SetStatusNote(
                    L"이 파일을 재생할 수 없습니다. 파일이 손상됐거나 "
                    L"지원하지 않는 형식일 수 있습니다.");
            ApplySubtitleSelection();
            g_pendingSubApply = false;
        }
    }

    // A-B 구간 반복: seek both sides back to A (Chrome included).
    if (g_abA >= 0 && g_abB > g_abA && !mpvPaused && mpvPos >= g_abB &&
        now - g_lastSeekMs > 800) {
        SeekTo(g_abA);
        return;
    }
    // Frame-step / 대사 이동 moved mpv only; resync Chrome once the
    // new position has settled.
    if (g_pendingChromeSyncMs && now >= g_pendingChromeSyncMs) {
        g_pendingChromeSyncMs = 0;
        char j[128];
        snprintf(j, sizeof j, "{\"cmd\":\"seek\",\"pos\":%.3f}",
                 ChromePosFor(mpvPos));
        BroadcastCmd(j);
        g_lastCorrectionMs = now;
    }
    if (g_pendingStart) {
        bool chromePlaying = connected && !chromePaused && reportMs > g_pendingStartMs &&
                             chromePos > 0.15;
        if (chromePlaying) {
            char b[64];
            snprintf(b, sizeof b, "%.3f",
                     chromePos + g_set.audioDelayMs / 1000.0);
            g_mpv.Cmd({"seek", b, "absolute"});
            g_mpv.SetProp("pause", "no");
            g_pendingStart = false;
            g_pendingChromeStartPos = -1;
            g_lastCorrectionMs = now;
        } else if (now - g_pendingStartMs > 12000) {
            g_mpv.SetProp("pause", "no");
            g_pendingStart = false;
            g_pendingChromeStartPos = -1;
            g_lastCorrectionMs = now;
        }
        return;
    }

    // Language/translate change: reload the whole audio page so
    // recognition restarts in the new language. The page reconnects
    // over /events and the server sends load at the current position.
    // Sound is always native, so the reload gap is inaudible; only
    // captions pause briefly. The bubble guard keeps the bubble
    // hidden across the reload when the toggle is off. (The caption
    // toggle itself never schedules this.)
    if (g_captionRestartDueMs && now >= g_captionRestartDueMs) {
        g_captionRestartDueMs = 0;
        if (ChromeRunning() && !g_mpv.GetFlag("eof-reached", false)) {
            BroadcastCmd("{\"cmd\":\"reload\"}");
            g_lastCorrectionMs = now;
            CaptionToggleLog("audio page reload for language change");
        }
    }

    // End of file: repeat mode decides (없음=목록 한 번, 한 파일, 전체 반복).
    if (!g_eofHandled && g_mpv.GetFlag("eof-reached", false)) {
        g_eofHandled = true;
        std::wstring file;
        { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; }
        ClearResumePos(file);  // finished: next open starts from the top
        g_set.lastPos = 0;
        SaveSettings();
        int next = g_set.shuffle
            ? NextIndexShuffle(g_playIndex, (int)g_playlist.size(),
                               g_set.repeatMode, (int)NowMs() ^ rand())
            : NextIndexOnEof(g_playIndex, (int)g_playlist.size(),
                             g_set.repeatMode);
        if (next >= 0 && next != g_playIndex) {
            LoadFileAt(next);
        } else if (next == g_playIndex) {
            SeekTo(0);
            g_mpv.SetProp("pause", "no");
            BroadcastCmd("{\"cmd\":\"play\",\"pos\":0}");
        } else {
            BroadcastCmd("{\"cmd\":\"pause\"}");
        }
        return;
    }

    // 이어보기 위치를 주기적으로 저장 (갑자기 종료돼도 남도록).
    static long long lastPosSaveMs = 0;
    if (!mpvPaused && mpvPos > 0 && now - lastPosSaveMs > 5000) {
        lastPosSaveMs = now;
        SaveCurrentPosition();
        SaveSettings();
    }
    if (!connected || now - reportMs > 3000) return;
    if (mpvPaused && !chromePaused) {
        BroadcastCmd("{\"cmd\":\"pause\"}");
        return;
    }
    if (!mpvPaused && chromePaused && now - g_lastSeekMs > 1500) {
        char j[128];
        snprintf(j, sizeof j, "{\"cmd\":\"play\",\"pos\":%.3f}",
                 ChromePosFor(mpvPos));
        BroadcastCmd(j);
        g_lastCorrectionMs = now;
        return;
    }
    if (!mpvPaused && !chromePaused) {
        // Error against the target offset (chrome behind video by the
        // audio delay), not against zero.
        double diff = (chromePos - mpvPos) + g_set.audioDelayMs / 1000.0;
        // Reload-seeking the Chrome stream stalls ~2.5s in loudnorm
        // buffering and interrupts the pending play() (AbortError shown
        // as "재생 시작 실패"), so a 0.8s threshold looped forever
        // (measured 2026-12-20). Nudge the audio rate instead and only
        // reload-seek on a large drift.
        static int nudge = 0;  // -1 slow, 0 normal, +1 fast
        if (std::fabs(diff) > 4.0 && now - g_lastCorrectionMs > 8000 &&
            now - g_lastSeekMs > 3000) {
            char j[128];
            snprintf(j, sizeof j, "{\"cmd\":\"seek\",\"pos\":%.3f}",
                     ChromePosFor(mpvPos));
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
    ID_SEEK, ID_VOL, ID_STATUS, ID_TIME, ID_MUSIC,
    ID_MENU_PLAY = 2001, ID_MENU_BACK, ID_MENU_FWD, ID_MENU_PLAYLIST,
    ID_MENU_FULL, ID_MENU_SETTINGS, ID_MENU_CAPTION, ID_MENU_CAPTION_TOGGLE,
    ID_MENU_OPEN, ID_MENU_OPEN_FOLDER, ID_MENU_STOP, ID_MENU_SCREENSHOT,
    ID_MENU_MUTE, ID_MENU_INFO, ID_MENU_EXIT,
    ID_MENU_CC_TOGGLE = 3300, ID_MENU_SUB_FILE = 3301, ID_MENU_SUB_OFF = 3302,
    ID_MENU_SUB_TRANSLATE = 3303, ID_MENU_WHISPER = 3304,
    ID_MENU_SUB_EXPLORER = 3305, ID_MENU_BATCH_FILES = 3306,
    ID_MENU_BATCH_FOLDER = 3307, ID_MENU_SUB_SAVE_SMI = 3308,
    ID_MENU_SUB_SAVE_SRT = 3309, ID_MENU_SUB_SAVE_AS = 3310,
    ID_MENU_SUB_EDIT = 3311,
    ID_MENU_PROGRESS_SHOW = 3391,
    ID_MENU_OPEN_URL = 3392, ID_MENU_MINI = 3393, ID_MENU_CLIP_SAVE = 3394,
    ID_MENU_GESTURE = 3395, ID_MENU_HOTKEY_EDIT = 3396,
    ID_MENU_AB_A = 3312, ID_MENU_AB_B, ID_MENU_AB_CLEAR,
    ID_MENU_FRAME_BACK, ID_MENU_FRAME_FWD,
    ID_MENU_SPEED_DOWN, ID_MENU_SPEED_UP, ID_MENU_SPEED_RESET,
    ID_MENU_CHAPTER_PREV, ID_MENU_CHAPTER_NEXT,
    ID_MENU_BOOKMARK_ADD, ID_MENU_BOOKMARK_DEL_CUR, ID_MENU_BOOKMARK_DEL_ALL,
    ID_MENU_SUB_PREV, ID_MENU_SUB_NEXT,
    ID_MENU_AUDIO_DELAY_DOWN, ID_MENU_AUDIO_DELAY_UP,
    ID_MENU_AUDIO_DELAY_RESET,
    ID_MENU_HOTKEYS, ID_MENU_FILE_INFO,
    ID_MENU_FLIP_H, ID_MENU_FLIP_V, ID_MENU_DEINTERLACE,
    ID_MENU_SHOT_SUB, ID_MENU_SHOT_VIDEO, ID_MENU_SHOT_FOLDER,
    ID_MENU_SECONDARY_OFF,
    ID_MENU_OPEN_FOLDER_REC, ID_MENU_PLAYLIST_SAVE, ID_MENU_PLAYLIST_LOAD,
    ID_MENU_SORT_ASC, ID_MENU_SORT_DESC, ID_MENU_SHUFFLE,
    ID_MENU_ALWAYS_TOP, ID_MENU_WINSIZE_100, ID_MENU_WINSIZE_50,
    ID_MENU_WINSIZE_FIT, ID_PL_PLAY, ID_PL_REMOVE, ID_PL_EXPLORER,
    ID_SPEED_BASE = 3000, ID_AUDIO_BASE = 3100, ID_SUB_BASE = 3200,
    ID_RECENT_BASE = 3400, ID_REPEAT_BASE = 3500, ID_ASPECT_BASE = 3510,
    ID_ROTATE_BASE = 3520, ID_SUBDELAY_BASE = 3540,
    ID_THEME_BASE = 3550, ID_ICONSET_BASE = 3560,
    ID_CHAPTER_BASE = 3570, ID_BOOKMARK_BASE = 3700,
    ID_EQ_BASE = 3730, ID_CHANNEL_BASE = 3740, ID_TONE_BASE = 3750,
    ID_COLOR_PRESET_BASE = 3760, ID_SUBSTYLE_BASE = 3770,
    ID_SECONDARY_BASE = 3780,
    ID_AUDIO_DEVICE_BASE = 3900  // 오디오 출력장치 (v2.0.32), +100
};
static const double kRates[] = {0.5, 0.75, 1.0, 1.25, 1.5, 2.0};
static const int kRateCount = (int)(sizeof(kRates) / sizeof(kRates[0]));
static const int kSubDelaySteps[] = {-1000, -500, -100, 0, 100, 500,
                                     1000};  // 0 = 초기화 (v2.0.27)
static HWND g_btnPlay = nullptr, g_btnSpeed = nullptr, g_btnCc = nullptr;
static HWND g_btnMute = nullptr, g_btnUpdate = nullptr, g_btnCaption = nullptr;
static HWND g_seek = nullptr, g_vol = nullptr, g_status = nullptr, g_time = nullptr;
static HWND g_musicLabel = nullptr;  // 음악 파일명/메타데이터 표시 (영상 영역 하단)
static HWND g_tooltip = nullptr;
static bool g_fullscreen = false;
static WINDOWPLACEMENT g_savedPlacement{sizeof(WINDOWPLACEMENT)};
static LONG_PTR g_savedStyle = 0;
static bool g_barVisible = true;
static bool g_miniMode = false;  // 미니 모드: bar hidden, bottom hover shows it
static bool g_miniBarShown = false;
static bool BarShown() { return g_barVisible && (!g_miniMode || g_miniBarShown); }
static long long g_lastMouseMs = 0;
// Last cursor position that counted as activity (v2.0.36). The
// fullscreen auto-hide used to trust WM_MOUSEMOVE timestamps
// alone; a synthetic WM_MOUSEMOVE (window shown/hidden/moved
// under a stationary cursor, overlay transitions) reset the
// idle timer and could re-show the bar forever, which is how
// the user saw the bar never disappear. Activity now means the
// cursor actually moved, polled in the timer as well as on
// WM_MOUSEMOVE, so synthetic messages cannot keep the bar up.
static POINT g_lastMousePos{-10000, -10000};
static bool CursorMovedEnough(POINT a, POINT b) {
    return std::abs(a.x - b.x) > 2 || std::abs(a.y - b.y) > 2;
}
static bool NoteMouseActivity() {
    POINT pt;
    if (!GetCursorPos(&pt)) return false;
    if (!CursorMovedEnough(pt, g_lastMousePos)) return false;
    g_lastMousePos = pt;
    g_lastMouseMs = NowMs();
    return true;
}
static HWND g_barBg = nullptr;  // opaque bar background (v2.0.36)
static bool g_seekDragging = false;
static bool g_menuOpen = false;
static bool g_settingsOpen = false;
static bool g_cursorHidden = false;
static std::wstring g_statusNote;
static long long g_statusNoteMs = 0;
static const int BAR_H = 94;  // v2.0.29: seek 28 + buttons 36 + status 16, 12px side padding  // at 96 DPI; scaled by g_dpi in Layout
static int g_dpi = 96;
static int BarH() { return DpiScale(BAR_H, g_dpi); }
static HFONT g_font = nullptr;
static HFONT g_fontSemi = nullptr;   // bar text buttons / time
static HFONT g_fontSmall = nullptr;  // status line
static HFONT g_iconFont = nullptr;
static int g_barDividerX[2] = {-1, -1};  // group dividers (Layout)

static void OpenCaptionSettingsUi(HWND owner);  // fwd
static void TogglePlaylistWindow();     // fwd
static void DockPlaylistToMain();       // fwd
static HWND g_playlistWnd = nullptr;
static bool g_playlistWasOpen = false;


// Cached theme brushes for WM_CTLCOLOR* (recreated when theme changes).
static HBRUSH ThemeBrush(COLORREF color, int slot) {
    static HBRUSH brushes[2] = {nullptr, nullptr};
    static COLORREF colors[2] = {0, 0};
    static bool init[2] = {false, false};
    if (!init[slot] || colors[slot] != color) {
        if (brushes[slot]) DeleteObject(brushes[slot]);
        brushes[slot] = CreateSolidBrush(color);
        colors[slot] = color;
        init[slot] = true;
    }
    return brushes[slot];
}
static HBRUSH BarBrush() { return ThemeBrush(Theme().barBg, 0); }
static HBRUSH ListBrush() { return ThemeBrush(Theme().listBg, 1); }
// Show a theme now (main bar + playlist repaint). Does not save:
// callers decide (menu/확인 save, settings preview does not).
static int g_themeApplies = 0;  // selftest instrumentation
static void ApplyTheme(int index) {
    int want = std::clamp(index, 0, kThemeCount - 1);
    // Already showing this theme (settings 적용 after the combo
    // preview, menu re-select, 취소 with no preview change):
    // repainting everything synchronously here is what made the
    // bar buttons flicker like they were being recreated on
    // every 적용 (v2.0.37 user report). Nothing changed, so
    // draw nothing.
    if (want == g_themeIndex) return;
    g_themeIndex = want;
    g_themeApplies++;
    if (g_main) ApplyThemeChrome(g_main);
    if (g_playlistWnd) ApplyThemeChrome(g_playlistWnd);
    if (g_main) {
        RedrawWindow(g_main, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
        int ids[] = {ID_OPEN, ID_PLAY, ID_BACK, ID_FWD, ID_SPEED, ID_AUDIO,
                     ID_CC, ID_PLAYLIST, ID_MUTE, ID_UPDATE,
                     ID_CAPTION_TOGGLE, ID_FULL, ID_SETTINGS,
                     ID_SEEK, ID_VOL, ID_STATUS, ID_TIME, ID_MUSIC};
        for (int id : ids) {
            HWND c = GetDlgItem(g_main, id);
            // RDW_ERASE+UPDATENOW: the volume trackbar otherwise keeps
            // its old background (its thumb does not move on theme
            // change, unlike the seek bar).
            if (c) RedrawWindow(c, nullptr, nullptr,
                                RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
        }
    }
    if (g_barBg)
        RedrawWindow(g_barBg, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
    if (g_playlistWnd)
        RedrawWindow(g_playlistWnd, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN |
                         RDW_UPDATENOW);
}
// Show an icon set now (main bar + playlist marker repaint). Does
// not save: callers decide, same contract as ApplyTheme.
static void ApplyIconSet(int index);
static void InvalidateBarButtons() {
    if (!g_main) return;
    int ids[] = {ID_OPEN, ID_PLAY, ID_BACK, ID_FWD, ID_SPEED, ID_AUDIO,
                 ID_CC, ID_PLAYLIST, ID_MUTE, ID_UPDATE,
                 ID_CAPTION_TOGGLE, ID_FULL, ID_SETTINGS};
    for (int id : ids) {
        HWND c = GetDlgItem(g_main, id);
        // No erase: DrawBarButton fills the whole rect itself,
        // erasing first only adds a blank frame (flicker).
        if (c) InvalidateRect(c, nullptr, FALSE);
    }
}

static int g_iconApplies = 0;  // selftest instrumentation
static void ApplyIconSet(int index) {
    int want = std::clamp(index, 0, kIconSetCount - 1);
    if (want == g_iconSetIndex) return;  // same flicker reason
    g_iconSetIndex = want;
    g_iconApplies++;
    InvalidateBarButtons();
    if (g_playlistWnd)
        RedrawWindow(g_playlistWnd, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN |
                         RDW_UPDATENOW);
}
static void SetCursorHidden(bool hide) {
    if (hide == g_cursorHidden) return;
    g_cursorHidden = hide;
    ShowCursor(hide ? FALSE : TRUE);
}

// Opaque menu-bar background (v2.0.36, user: "메뉴바가 배경이
// 투명하면 어떡하냐"). The bar has no window of its own -- the
// controls are main-window children and the background was only
// painted in the main window's WM_ERASEBKGND. In fullscreen the
// video child covers the whole client area (the bar overlays
// it), so that paint was hidden under the video and the gaps
// between controls showed the video through (measured: bar-row
// gap pixels were the red test video, not the skin color).
// This child window sits above the video and below the
// controls, filled with the skin bar color in both windowed
// and fullscreen modes. HTTRANSPARENT keeps clicks/wheel/
// double-click on bar gaps going to the video/main as before.
static LRESULT CALLBACK BarBgProc(HWND hwnd, UINT msg, WPARAM wp,
                                  LPARAM lp) {
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_ERASEBKGND: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect((HDC)wp, &rc, BarBrush());
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(dc, &rc, BarBrush());
        const ThemePalette& t = Theme();
        HBRUSH line = CreateSolidBrush(MixColor(t.barBg, t.barText, 0.20));
        RECT sep{rc.left, rc.top, rc.right, rc.top + 1};
        FillRect(dc, &sep, line);
        if (g_barDividerX[1] > 0) {
            int top = DpiScale(40, g_dpi);
            RECT div{g_barDividerX[1], top, g_barDividerX[1] + 1,
                     top + DpiScale(24, g_dpi)};
            FillRect(dc, &div, line);
        }
        DeleteObject(line);
        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void EnsureBarBgClass(HINSTANCE inst) {
    static bool registered = false;
    if (registered) return;
    registered = true;
    WNDCLASSW wc{};
    wc.lpfnWndProc = BarBgProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"EasyPlayerBarBg";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassW(&wc) &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        registered = false;
}

static bool UpdateButtonVisible() {
    std::lock_guard<std::mutex> lk(g_updateMutex);
    return g_update.state == "available" || g_update.state == "downloading" ||
           g_update.state == "installing";
}


// v2.0.33 (user: maximize is fine, but on restore the video
// width starts slightly small and then spreads): the geometry is
// already final inside the WM_SIZE handler (measured: a single
// WM_SIZE, video area and mpv child exactly client-minus-bar),
// and mpv's own frame is letterboxed correctly -- but mpv's VO
// presents a frame at the new size only 1-2 vsync later
// (measured osd-width/height lag 18-31ms while playing, 4-15ms
// paused). Until then DWM stretches the old maximized swapchain
// buffer into the restored child window, so the video keeps the
// maximized letterbox fraction (narrower than the restored one
// on a wide maximized area) and spreads to the final width when
// mpv presents. Fix: before a restore is applied (SC_RESTORE),
// grab the current frame (mpv screenshot-raw "subtitles"; its
// dimensions already follow aspect override/rotation), pre-scale
// it to the restored video rect, and show it in a
// mouse-transparent overlay child over the mpv window in the
// same WM_SIZE handling, so the first composed restored frame
// already has the final video width. The overlay hides once
// (v2.0.34 correction: as a child of g_video -- the same parent
// as mpv's window -- that overlay NEVER covered the video:
// measured 2026-12-21, a green test window as g_video child
// stayed invisible under the playing video, while the same
// window as a child of the main window covered it fully. mpv's
// flip-model swapchain is promoted above sibling windows inside
// g_video, so the stretched old frame showed through and the
// user still saw the spread. The overlay is now a child of the
// main window and covers the whole video area, black bars
// included, so no stretched wing can show beside it either.
// The same cover now also runs on maximize, where the measured
// first frame was the restored frame stretched too wide.)
// mpv's osd size matches the restored area and two DWM
// compositions have passed (600ms timeout fallback).
// Drag-restore has no SC_RESTORE, so WM_SIZE grabs then instead.
// Any failure (no video, screenshot error) restores as before.
static HWND g_restoreOverlay = nullptr;
static HBITMAP g_overlayBmp = nullptr;  // pending or active
static int g_overlayBmpW = 0, g_overlayBmpH = 0;
// Target area; atomic because the hide watcher reads it while
// Layout may retarget it mid-transition (v2.0.35 fullscreen).
static std::atomic<int> g_overlayAreaW{0}, g_overlayAreaH{0};
static RECT g_overlayVideoRect{};  // in g_video coordinates
static bool g_overlayPending = false;
static bool g_overlayActive = false;
static bool g_wasZoomed = false;
static std::atomic<int> g_overlayGen{0};
static std::atomic<bool> g_overlayStop{false};

// Letterboxed video rect inside an area, matching mpv's own
// rounding (measured: 1280x720 in 884x467 -> x=27 w=830;
// in 1024x651 -> y=37 h=576). fill = aspectMode 3 (stretch).
static RECT VideoRectInArea(int areaW, int areaH, int imgW, int imgH,
                            bool fill) {
    RECT r{0, 0, areaW, areaH};
    if (fill || areaW <= 0 || areaH <= 0 || imgW <= 0 || imgH <= 0)
        return r;
    double scale = std::min((double)areaW / imgW, (double)areaH / imgH);
    int w = std::clamp((int)llround(imgW * scale), 1, areaW);
    int h = std::clamp((int)llround(imgH * scale), 1, areaH);
    r.left = (areaW - w) / 2;
    r.top = (areaH - h) / 2;
    r.right = r.left + w;
    r.bottom = r.top + h;
    return r;
}
static LRESULT CALLBACK RestoreOverlayProc(HWND hwnd, UINT msg, WPARAM wp,
                                           LPARAM lp) {
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;  // clicks/drag pass to the video below
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (g_overlayBmp) {
            RECT cr{};
            GetClientRect(hwnd, &cr);
            HDC mem = CreateCompatibleDC(dc);
            HGDIOBJ old = SelectObject(mem, g_overlayBmp);
            SetStretchBltMode(dc, COLORONCOLOR);
            StretchBlt(dc, 0, 0, cr.right, cr.bottom, mem, 0, 0,
                       g_overlayBmpW, g_overlayBmpH, SRCCOPY);
            SelectObject(mem, old);
            DeleteDC(mem);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static bool EnsureRestoreOverlayWindow(bool topLevel = false) {
    // Parent must be the MAIN window, not g_video: mpv's
    // swapchain plane sits above sibling windows inside g_video
    // (measured, see overlay section comment), so a g_video
    // child overlay is invisible over the video.
    // Fullscreen ENTER uses a top-level overlay instead
    // (v2.0.35, DXGI-measured): as a child sized to the
    // monitor inside the still-windowed parent it composed
    // clipped (red width 764px in the windowed window), then
    // stretched through intermediate sizes (2167px) before
    // settling at 1920px. A top-level window at the monitor
    // rect shows the final frame at once while the main
    // window resizes underneath it.
    if (g_restoreOverlay && IsWindow(g_restoreOverlay) &&
        GetParent(g_restoreOverlay) == (topLevel ? nullptr : g_main))
        return true;
    if (g_restoreOverlay && IsWindow(g_restoreOverlay)) {
        DestroyWindow(g_restoreOverlay);
        g_restoreOverlay = nullptr;
    }
    if (!g_main) return false;
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = RestoreOverlayProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"EasyPlayerRestoreOverlay";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        if (!RegisterClassW(&wc) &&
            GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return false;
        registered = true;
    }
    g_restoreOverlay = CreateWindowExW(
        topLevel ? (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) : 0,
        L"EasyPlayerRestoreOverlay", L"",
        topLevel ? WS_POPUP : (WS_CHILD | WS_CLIPSIBLINGS),
        0, 0, 10, 10, topLevel ? nullptr : g_main, nullptr,
        GetModuleHandleW(nullptr), nullptr);
    return g_restoreOverlay != nullptr;
}
// v2.0.34: during the transition the mpv window itself is
// hidden. Measured with DXGI desktop duplication: even as a
// main-window child the overlay did not cover the first 1-2
// composed frames after restore/maximize -- mpv's flip-model
// plane stayed on top showing the stretched old buffer, then
// the overlay/new frame took over. A hidden window has no
// plane, so the first composed frame is the overlay.
static void SetMpvKidsVisible(bool visible) {
    if (!g_video) return;
    for (HWND c = GetWindow(g_video, GW_CHILD); c;
         c = GetWindow(c, GW_HWNDNEXT))
        if (c != g_restoreOverlay)
            ShowWindow(c, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
}
static void HideRestoreOverlay() {
    g_overlayGen++;
    g_overlayActive = false;
    g_overlayPending = false;
    SetMpvKidsVisible(true);
    if (g_restoreOverlay && IsWindow(g_restoreOverlay))
        ShowWindow(g_restoreOverlay, SW_HIDE);
    if (g_overlayBmp) {
        DeleteObject(g_overlayBmp);
        g_overlayBmp = nullptr;
    }
    g_overlayBmpW = g_overlayBmpH = 0;
}
static void DestroyRestoreOverlay() {
    g_overlayStop = true;
    HideRestoreOverlay();
    if (g_restoreOverlay && IsWindow(g_restoreOverlay))
        DestroyWindow(g_restoreOverlay);
    g_restoreOverlay = nullptr;
}
// Pre-scale the screenshot (bgr0/bgra, top-down) to the video
// rect size. Two-step when shrinking a lot: COLORONCOLOR to at
// most 2x the destination first (measured 4K->1043px: HALFTONE
// alone 18ms, COLORONCOLOR 0.4ms), then HALFTONE.
static HBITMAP ScaleScreenshotToBitmap(const unsigned char* data,
                                       int stride, int srcW, int srcH,
                                       int dstW, int dstH) {
    HDC dc = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(dc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = dstW;
    bi.bmiHeader.biHeight = -dstH;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits,
                                   nullptr, 0);
    if (!bmp) {
        DeleteDC(mem);
        ReleaseDC(nullptr, dc);
        return nullptr;
    }
    HGDIOBJ old = SelectObject(mem, bmp);
    BITMAPINFO sbi{};
    sbi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    sbi.bmiHeader.biWidth = srcW;
    sbi.bmiHeader.biHeight = -srcH;
    sbi.bmiHeader.biPlanes = 1;
    sbi.bmiHeader.biBitCount = 32;
    sbi.bmiHeader.biCompression = BI_RGB;
    // mpv stride may exceed srcW*4; StretchDIBits needs a packed
    // source, so repack when padded.
    std::vector<unsigned char> packed;
    const unsigned char* src = data;
    if (stride != srcW * 4) {
        packed.resize((size_t)srcW * srcH * 4);
        for (int y = 0; y < srcH; y++)
            memcpy(packed.data() + (size_t)y * srcW * 4,
                   data + (size_t)y * stride, (size_t)srcW * 4);
        src = packed.data();
    }
    int midW = std::min(srcW, dstW * 2);
    int midH = std::min(srcH, dstH * 2);
    if (midW < srcW || midH < srcH) {
        HDC midDc = CreateCompatibleDC(dc);
        BITMAPINFO mbi = bi;
        mbi.bmiHeader.biWidth = midW;
        mbi.bmiHeader.biHeight = -midH;
        void* midBits = nullptr;
        HBITMAP midBmp = CreateDIBSection(midDc, &mbi, DIB_RGB_COLORS,
                                          &midBits, nullptr, 0);
        if (midBmp) {
            HGDIOBJ midOld = SelectObject(midDc, midBmp);
            SetStretchBltMode(midDc, COLORONCOLOR);
            StretchDIBits(midDc, 0, 0, midW, midH, 0, 0, srcW, srcH,
                          src, &sbi, DIB_RGB_COLORS, SRCCOPY);
            SetStretchBltMode(mem, HALFTONE);
            SetBrushOrgEx(mem, 0, 0, nullptr);
            StretchBlt(mem, 0, 0, dstW, dstH, midDc, 0, 0, midW, midH,
                       SRCCOPY);
            SelectObject(midDc, midOld);
            DeleteObject(midBmp);
            DeleteDC(midDc);
            SelectObject(mem, old);
            DeleteDC(mem);
            ReleaseDC(nullptr, dc);
            return bmp;
        }
        DeleteDC(midDc);
    }
    SetStretchBltMode(mem, HALFTONE);
    SetBrushOrgEx(mem, 0, 0, nullptr);
    StretchDIBits(mem, 0, 0, dstW, dstH, 0, 0, srcW, srcH, src, &sbi,
                  DIB_RGB_COLORS, SRCCOPY);
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, dc);
    return bmp;
}
// Grab the current frame and pre-render it for the restored
// area. Returns false (restore proceeds without overlay) when
// there is no video or the screenshot fails.
static bool PrepareRestoreOverlay(int areaW, int areaH) {
    if (areaW <= 0 || areaH <= 0 || !g_mpv.h || !g_mpv.command_node ||
        !g_mpv.free_node_contents)
        return false;
    if (g_mpv.GetDouble("dwidth", 0) <= 0 ||
        g_mpv.GetDouble("dheight", 0) <= 0)
        return false;  // idle / audio only: nothing to spread
    mpv_node args[2]{};
    args[0].format = MPV_FORMAT_STRING;
    args[0].u.string = (char*)"screenshot-raw";
    args[1].format = MPV_FORMAT_STRING;
    args[1].u.string = (char*)"subtitles";
    mpv_node_list list{2, args, nullptr};
    mpv_node cmd{};
    cmd.format = MPV_FORMAT_NODE_ARRAY;
    cmd.u.list = &list;
    mpv_node result{};
    if (g_mpv.command_node(g_mpv.h, &cmd, &result) < 0) return false;
    long long imgW = 0, imgH = 0, stride = 0;
    std::string fmt;
    const unsigned char* data = nullptr;
    size_t dataSize = 0;
    if (result.format == MPV_FORMAT_NODE_MAP && result.u.list) {
        for (int i = 0; i < result.u.list->num; i++) {
            const char* k = result.u.list->keys[i];
            mpv_node& v = result.u.list->values[i];
            if (!strcmp(k, "w")) imgW = v.u.int64;
            else if (!strcmp(k, "h")) imgH = v.u.int64;
            else if (!strcmp(k, "stride")) stride = v.u.int64;
            else if (!strcmp(k, "format"))
                fmt = v.u.string ? v.u.string : "";
            else if (!strcmp(k, "data") &&
                     v.format == MPV_FORMAT_BYTE_ARRAY && v.u.ba) {
                data = (const unsigned char*)v.u.ba->data;
                dataSize = v.u.ba->size;
            }
        }
    }
    bool ok = data && imgW > 0 && imgH > 0 && stride >= imgW * 4 &&
              dataSize >= (size_t)stride * (size_t)imgH &&
              (fmt == "bgr0" || fmt == "bgra");
    HBITMAP bmp = nullptr;
    RECT vr{};
    if (ok) {
        vr = VideoRectInArea(areaW, areaH, (int)imgW, (int)imgH,
                             g_set.aspectMode == 3);
        HBITMAP frame = ScaleScreenshotToBitmap(
            data, (int)stride, (int)imgW, (int)imgH,
            vr.right - vr.left, vr.bottom - vr.top);
        if (frame) {
            // Compose the full video area (black bars + frame):
            // covering only the video rect would leave the
            // stretched old frame's wings visible beside it
            // whenever the old letterbox fraction is wider
            // (maximize direction, measured 2463px vs 1626px).
            HDC dc = GetDC(nullptr);
            HDC mem = CreateCompatibleDC(dc);
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = areaW;
            bi.bmiHeader.biHeight = -areaH;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits,
                                   nullptr, 0);
            if (bmp) {
                HGDIOBJ old = SelectObject(mem, bmp);
                RECT full{0, 0, areaW, areaH};
                FillRect(mem, &full,
                         (HBRUSH)GetStockObject(BLACK_BRUSH));
                HDC fdc = CreateCompatibleDC(dc);
                HGDIOBJ fold = SelectObject(fdc, frame);
                BitBlt(mem, vr.left, vr.top, vr.right - vr.left,
                       vr.bottom - vr.top, fdc, 0, 0, SRCCOPY);
                SelectObject(fdc, fold);
                DeleteDC(fdc);
                SelectObject(mem, old);
            }
            DeleteDC(mem);
            ReleaseDC(nullptr, dc);
            DeleteObject(frame);
        }
        ok = bmp != nullptr;
    }
    g_mpv.free_node_contents(&result);
    if (!ok) return false;
    if (g_overlayBmp) DeleteObject(g_overlayBmp);
    g_overlayBmp = bmp;
    g_overlayBmpW = areaW;
    g_overlayBmpH = areaH;
    g_overlayAreaW = areaW;
    g_overlayAreaH = areaH;
    g_overlayVideoRect = vr;
    g_overlayPending = true;
    return true;
}
// Show the prepared overlay over the mpv window at the final
// video rect and start the hide watcher. Grabs fresh when the
// pending snapshot was prepared for a different area (e.g.
// drag-restore, or DPI changed across monitors).
static bool ActivateRestoreOverlay(int areaW, int areaH,
                                   bool topLevel = false,
                                   int screenX = 0, int screenY = 0) {
    if (!EnsureRestoreOverlayWindow(topLevel)) return false;
    // Rapid retarget (e.g. Enter pressed again while the enter
    // overlay is still up): the active bitmap was composed for
    // the old area, so stretching it to the new area would show
    // exactly the wrong letterbox fraction. Re-grab for the new
    // area; the old overlay stays visible (mpv hidden) during
    // the grab, so no stretched frame can compose meanwhile.
    // A few px of prediction error keeps the pending bitmap
    // (re-grabbing then only adds latency, measured v2.0.34).
    if (g_overlayActive &&
        (abs(areaW - g_overlayAreaW.load()) > 8 ||
         abs(areaH - g_overlayAreaH.load()) > 8))
        PrepareRestoreOverlay(areaW, areaH);
    if (!g_overlayActive && !g_overlayPending) {
        if (!PrepareRestoreOverlay(areaW, areaH)) return false;
    }
    // A pending snapshot prepared for a predicted area is used
    // as-is even if the actual area differs by a few px (the
    // paint stretches it): re-grabbing here blocks the UI thread
    // on screenshot-raw while DWM composes the stretched frame
    // (measured on maximize: overlay arrived ~50ms late).
    g_overlayPending = false;
    g_overlayActive = true;
    g_overlayAreaW = areaW;
    g_overlayAreaH = areaH;
    int gen = ++g_overlayGen;
    SetMpvKidsVisible(false);
    // Top-level (fullscreen enter) stays topmost so the main
    // window's own HWND_TOP resize cannot cover it mid-way.
    SetWindowPos(g_restoreOverlay,
                 topLevel ? HWND_TOPMOST : HWND_TOP,
                 topLevel ? screenX : 0, topLevel ? screenY : 0,
                 areaW, areaH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    UpdateWindow(g_restoreOverlay);  // paint before DWM composes
    HWND main = g_main;
    std::thread([gen, main]() {
        // Hide once mpv presents at the target size: osd size
        // matches the (possibly retargeted) overlay area, then
        // compositions so the correct mpv frame is on screen
        // before the overlay goes away. The area is re-read
        // every poll: Layout retargets it when the actual area
        // differs from the prediction, and fullscreen exit
        // passes through intermediate sizes (style restore,
        // then placement) whose osd match must not end the
        // cover early -- after the flushes the match is
        // rechecked, and a mismatch keeps waiting with mpv
        // hidden again. Deadline, not iteration count:
        // Sleep(1) rounds up to the ~15.6ms timer granularity,
        // so counting iterations would keep the overlay up for
        // seconds when osd never matches (measured in selftest).
        using DwmFlushFn = HRESULT(WINAPI*)();
        static DwmFlushFn flush = []() -> DwmFlushFn {
            HMODULE m = LoadLibraryW(L"dwmapi.dll");
            return m ? (DwmFlushFn)GetProcAddress(m, "DwmFlush")
                     : nullptr;
        }();
        auto osdMatches = []() {
            return (int)g_mpv.GetDouble("osd-width", 0) ==
                       g_overlayAreaW.load() &&
                   (int)g_mpv.GetDouble("osd-height", 0) ==
                       g_overlayAreaH.load();
        };
        long long deadline = NowMs() + 1000;
        while (!g_overlayStop && NowMs() < deadline) {
            if (gen != g_overlayGen) return;
            if (!osdMatches()) { Sleep(1); continue; }
            // Give mpv a few compositions to present a new-size
            // frame while still hidden: unhiding as soon as the
            // osd size matched let its plane reappear with the
            // stretched old buffer for one frame (measured on
            // maximize, v2.0.34).
            if (flush) { flush(); flush(); flush(); flush(); }
            if (gen != g_overlayGen) return;
            if (!osdMatches()) continue;  // retargeted meanwhile
            SetMpvKidsVisible(true);
            if (flush) { flush(); flush(); }
            if (gen != g_overlayGen) return;
            if (osdMatches()) break;
            SetMpvKidsVisible(false);  // area moved again; re-cover
        }
        if (gen == g_overlayGen) SetMpvKidsVisible(true);
        if (!g_overlayStop && main && IsWindow(main))
            PostMessageW(main, WM_APP_RESTORE_OVERLAY_HIDE, gen, 0);
    }).detach();
    return true;
}
// Called from Layout: an active overlay follows the actual
// video area. v2.0.34 dropped the cover (and unhid mpv) on any
// size mismatch, which is exactly what a transition produces
// when the predicted area is off or intermediate sizes pass
// through (fullscreen exit: style restore, then placement) --
// the stretched old buffer then composed before any re-grab
// could cover it. Stretching the composed bitmap to the actual
// area keeps the final letterbox fraction (a few px of error
// at most), and the watcher retargets to the new area.
static void RestoreOverlayLayoutSync(int w, int videoH) {
    if (!g_overlayActive) return;
    // Top-level overlay (fullscreen enter) already sits at the
    // final monitor rect; intermediate Layout sizes must not
    // retarget or resize it.
    if (g_restoreOverlay && IsWindow(g_restoreOverlay) &&
        !GetParent(g_restoreOverlay))
        return;
    g_overlayAreaW = w;
    g_overlayAreaH = videoH;
    if (g_restoreOverlay && IsWindow(g_restoreOverlay)) {
        SetWindowPos(g_restoreOverlay, HWND_TOP, 0, 0, w, videoH,
                     SWP_NOACTIVATE);
        // Repaint synchronously: entering fullscreen/maximize,
        // the overlay was shown at the target size inside the
        // smaller window, so its surface only holds the clipped
        // portion; after the parent expands, the newly exposed
        // region composed black for one frame before the
        // pending WM_PAINT landed (measured enter: red width
        // 764px for one sample, then 1920px). Painting here,
        // inside the WM_SIZE handling, fills it before DWM
        // composes the expanded window.
        InvalidateRect(g_restoreOverlay, nullptr, FALSE);
        UpdateWindow(g_restoreOverlay);
    }
}
// Restored video-area size predicted from the normal placement,
// for grabbing the snapshot before SC_RESTORE is applied.
static bool PredictRestoreArea(int& areaW, int& areaH) {
    if (!g_main) return false;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(g_main, &wp)) return false;
    int outerW = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
    int outerH = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
    RECT r{0, 0, 1000, 1000};
    DWORD style = (DWORD)GetWindowLongPtrW(g_main, GWL_STYLE);
    DWORD exStyle = (DWORD)GetWindowLongPtrW(g_main, GWL_EXSTYLE);
    if (!AdjustWindowRectExForDpi(&r, style, FALSE, exStyle, g_dpi))
        return false;
    int clientW = outerW - ((r.right - r.left) - 1000);
    int clientH = outerH - ((r.bottom - r.top) - 1000);
    areaW = clientW;
    areaH = clientH - (BarShown() ? BarH() : 0);
    return areaW > 0 && areaH > 0;
}
// Maximized video-area size predicted from the monitor work
// area, for grabbing the snapshot before SC_MAXIMIZE is applied.
// A wrong guess is harmless: ActivateRestoreOverlay re-grabs at
// the actual area in WM_SIZE when the pending size differs.
static bool PredictMaximizeArea(int& areaW, int& areaH) {
    if (!g_main) return false;
    HMONITOR mon = MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    if (!mon || !GetMonitorInfoW(mon, &mi)) return false;
    RECT r{0, 0, 1000, 1000};
    DWORD style = (DWORD)GetWindowLongPtrW(g_main, GWL_STYLE);
    DWORD exStyle = (DWORD)GetWindowLongPtrW(g_main, GWL_EXSTYLE);
    if (!AdjustWindowRectExForDpi(&r, style, FALSE, exStyle, g_dpi))
        return false;
    int frameW = (r.right - r.left) - 1000;
    int frameH = (r.bottom - r.top) - 1000;
    int borderX = -r.left;         // left frame thickness
    int borderB = r.bottom - 1000; // bottom frame thickness
    // Maximized outer rect = work area expanded by the frame
    // thickness on the sides/top (measured 2560x1040 work ->
    // 2576x1048 outer at -8,-8, client 2560x1009).
    int clientW = (mi.rcWork.right - mi.rcWork.left) + 2 * borderX -
                  frameW;
    int clientH = (mi.rcWork.bottom - mi.rcWork.top) +
                  2 * borderB - frameH;
    areaW = clientW;
    areaH = clientH - (BarShown() ? BarH() : 0);
    return areaW > 0 && areaH > 0;
}
// Video-area size after leaving fullscreen, for grabbing the
// snapshot before the style/placement restore is applied
// (v2.0.35: Enter fullscreen had no overlay at all, so the old
// buffer stretched on both enter and exit -- measured enter
// 2463px -> 1920px, exit 812px -> 1043px for 16:9). The saved
// placement may be maximized, and the frame thickness comes
// from the saved style (the current style is WS_POPUP). Bar
// state after exit: g_barVisible is forced true, so the bar
// shows unless mini mode hides it.
static bool PredictFullscreenExitArea(int& areaW, int& areaH) {
    if (!g_main) return false;
    bool barAfter = !g_miniMode || g_miniBarShown;
    RECT r{0, 0, 1000, 1000};
    if (!AdjustWindowRectExForDpi(&r, (DWORD)g_savedStyle, FALSE,
                                  (DWORD)GetWindowLongPtrW(
                                      g_main, GWL_EXSTYLE),
                                  g_dpi))
        return false;
    int frameW = (r.right - r.left) - 1000;
    int frameH = (r.bottom - r.top) - 1000;
    int clientW = 0, clientH = 0;
    if (g_savedPlacement.showCmd == SW_SHOWMAXIMIZED) {
        HMONITOR mon =
            MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(mi)};
        if (!mon || !GetMonitorInfoW(mon, &mi)) return false;
        int borderX = -r.left;
        int borderB = r.bottom - 1000;
        clientW = (mi.rcWork.right - mi.rcWork.left) + 2 * borderX -
                  frameW;
        clientH = (mi.rcWork.bottom - mi.rcWork.top) + 2 * borderB -
                  frameH;
    } else {
        clientW = (g_savedPlacement.rcNormalPosition.right -
                   g_savedPlacement.rcNormalPosition.left) -
                  frameW;
        clientH = (g_savedPlacement.rcNormalPosition.bottom -
                   g_savedPlacement.rcNormalPosition.top) -
                  frameH;
    }
    areaW = clientW;
    areaH = clientH - (barAfter ? BarH() : 0);
    return areaW > 0 && areaH > 0;
}

// v2.0.32 (user: on maximize/restore the video first became a
// smaller size, then fitted the window): the old Layout moved
// ~20 children one by one with MoveWindow(..., TRUE), each
// forcing a synchronous erase/paint, and never resized mpv's own
// child window inside g_video -- mpv did that asynchronously on
// its VO thread, so a presented frame could show the video at
// the old (smaller) size inside the new window before it snapped
// to fit. Now every child (video area, mpv's render window, bar
// controls) is moved to its final rect in DeferWindowPos batches
// inside the WM_SIZE handler, before any paint, so the first
// frame at the new window size already has the video fitted
// exactly. DWM's maximize/restore snapshot animation is disabled
// separately (DisableDwmTransitions).
static int g_layoutMoves = 0;   // selftest instrumentation
static int g_layoutRaises = 0;  // selftest instrumentation
static void Layout() {
    if (!g_main) return;
    int prevDividerX = g_barDividerX[1];
    RECT rc;
    GetClientRect(g_main, &rc);
    int w = rc.right, h = rc.bottom;
    auto S = [](int v) { return DpiScale(v, g_dpi); };
    int barH = BarShown() ? BarH() : 0;
    int videoH = g_fullscreen ? h : std::max(0, h - barH);
    struct Move { HWND c; int x, y, cw, ch; };
    std::vector<Move> moves;
    if (g_video) moves.push_back({g_video, 0, 0, w, videoH});
    if (g_barBg)
        moves.push_back({g_barBg, 0, std::max(0, h - BarH()), w, BarH()});
    int y = h - barH;
    auto mv = [&](HWND c, int x, int cy, int cw, int ch) {
        if (c) moves.push_back({c, x, y + cy, cw, ch});
    };
    // v2.0.29 metrics: 12px side padding, 6px button gap, 36px
    // buttons, seek row aligned with the time label, muted status
    // line under the buttons.
    if (g_seek) mv(g_seek, S(12), S(2), std::max(S(50), w - S(164)), S(28));
    if (g_time) mv(g_time, w - S(144), S(6), S(132), S(20));
    const int by = S(34), bh = S(36);
    int x = S(12);
    auto btn = [&](HWND c, int cw) {
        mv(c, x, by, S(cw), bh);
        x += S(cw) + S(6);
    };
    btn(GetDlgItem(g_main, ID_OPEN), 38);
    btn(g_btnPlay, 44);
    btn(GetDlgItem(g_main, ID_BACK), 38);
    btn(GetDlgItem(g_main, ID_FWD), 38);
    g_barDividerX[0] = -1;
    // right group, anchored to the right edge:
    // speed, audio, CC (embedded subs), playlist, mute, volume(88px),
    // update?, chrome caption toggle, fullscreen, settings
    bool upd = UpdateButtonVisible();
    int rightW = S(68 + 6 + 38 + 6 + 64 + 6 + 38 + 6 + 34 + 6 + 88 + 6 +
                   (upd ? 38 + 6 : 0) + 64 + 6 + 38 + 6 + 38);
    int rx = std::max(x + S(16), w - S(12) - rightW);
    auto rbtn = [&](HWND c, int cw) {
        mv(c, rx, by, S(cw), bh);
        rx += S(cw) + S(6);
    };
    rbtn(g_btnSpeed, 68);
    rbtn(GetDlgItem(g_main, ID_AUDIO), 38);
    rbtn(g_btnCc, 64);
    rbtn(GetDlgItem(g_main, ID_PLAYLIST), 38);
    g_barDividerX[1] = rx - S(3);
    rbtn(g_btnMute, 34);
    if (g_vol) mv(g_vol, rx, by + S(4), S(88), S(28));
    rx += S(88) + S(6);
    if (g_btnUpdate) {
        mv(g_btnUpdate, rx, by, S(38), bh);
        if (upd) rx += S(38) + S(6);
    }
    rbtn(g_btnCaption, 64);
    rbtn(GetDlgItem(g_main, ID_FULL), 38);
    rbtn(GetDlgItem(g_main, ID_SETTINGS), 38);
    if (g_status) mv(g_status, S(14), S(74), std::max(S(50), w - S(28)), S(16));
    if (g_musicLabel)
        moves.push_back({g_musicLabel, S(40),
                         std::max(0, videoH - S(64)),
                         std::max(S(50), w - S(80)), S(52)});
    // Drop moves that would not change anything (v2.0.37).
    // Layout runs on menu open, bar show/hide, update-button
    // changes and every WM_SIZE; re-issuing DeferWindowPos for
    // ~20 controls already at their final rect still sends each
    // of them window-pos/size messages and repaints, which is
    // the "buttons are being recreated" flicker the user saw on
    // right-click and on 설정 적용. Only real changes move.
    bool barBgMoved = false;
    {
        std::vector<Move> changed;
        for (auto& m : moves) {
            RECT cr{};
            GetWindowRect(m.c, &cr);
            MapWindowPoints(HWND_DESKTOP, g_main, (POINT*)&cr, 2);
            if (cr.left == m.x && cr.top == m.y &&
                cr.right - cr.left == m.cw &&
                cr.bottom - cr.top == m.ch)
                continue;
            if (m.c == g_barBg) barBgMoved = true;
            changed.push_back(m);
        }
        moves.swap(changed);
    }
    g_layoutMoves += (int)moves.size();
    // Batch 1: main-window children (video area + bar), one
    // position update, no per-control synchronous repaint.
    if (!moves.empty()) {
        HDWP hdwp = BeginDeferWindowPos((int)moves.size());
        bool ok = hdwp != nullptr;
        for (auto& m : moves) {
            if (!ok) break;
            hdwp = DeferWindowPos(hdwp, m.c, nullptr, m.x, m.y, m.cw,
                                  m.ch,
                                  SWP_NOACTIVATE | SWP_NOZORDER);
            ok = hdwp != nullptr;
        }
        if (ok) EndDeferWindowPos(hdwp);
        else
            for (auto& m : moves)
                MoveWindow(m.c, m.x, m.y, m.cw, m.ch, FALSE);
    }
    // Batch 2: mpv's render window(s) inside the video area,
    // fitted exactly to it in the same WM_SIZE handling instead
    // of whenever mpv's VO thread gets around to it. (Separate
    // batch: DeferWindowPos requires one common parent.)
    if (g_video) {
        std::vector<HWND> kids;
        for (HWND c = GetWindow(g_video, GW_CHILD); c;
             c = GetWindow(c, GW_HWNDNEXT)) {
            if (c == g_restoreOverlay) continue;
            RECT cr{};
            GetWindowRect(c, &cr);
            MapWindowPoints(HWND_DESKTOP, g_video, (POINT*)&cr, 2);
            if (cr.left == 0 && cr.top == 0 &&
                cr.right - cr.left == w &&
                cr.bottom - cr.top == videoH)
                continue;  // already fitted; do not repaint mpv
            kids.push_back(c);
        }
        g_layoutMoves += (int)kids.size();
        if (!kids.empty()) {
            HDWP hdwp = BeginDeferWindowPos((int)kids.size());
            bool ok = hdwp != nullptr;
            for (HWND c : kids) {
                if (!ok) break;
                hdwp = DeferWindowPos(hdwp, c, nullptr, 0, 0, w,
                                      videoH,
                                      SWP_NOACTIVATE | SWP_NOZORDER);
                ok = hdwp != nullptr;
            }
            if (ok) EndDeferWindowPos(hdwp);
            else
                for (HWND c : kids)
                    MoveWindow(c, 0, 0, w, videoH, FALSE);
        }
    }
    RestoreOverlayLayoutSync(w, videoH);
    // Visibility + z-order, only when actually wrong (v2.0.37).
    // The old code ShowWindow'd and HWND_TOP-raised every bar
    // control on every Layout call; each raise recomposites and
    // repaints that control, so the whole bar flickered button
    // by button on right-click/적용 even though nothing had
    // moved. Buttons are created once in WM_CREATE and reused;
    // here we only fix an order that is genuinely broken (e.g.
    // a fresh mpv child covering the bar in fullscreen).
    auto setVis = [](HWND c, bool vis) {
        if (c && ((GetWindowLongPtrW(c, GWL_STYLE) & WS_VISIBLE) != 0) != vis)
            ShowWindow(c, vis ? SW_SHOW : SW_HIDE);
    };
    auto childIndex = [&](HWND target) {
        int i = 0;
        for (HWND c = GetWindow(g_main, GW_CHILD); c;
             c = GetWindow(c, GW_HWNDNEXT), i++)
            if (c == target) return i;
        return 1 << 30;
    };
    auto raise = [&](HWND c) {
        g_layoutRaises++;
        SetWindowPos(c, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    };
    int ids[] = {ID_OPEN, ID_PLAY, ID_BACK, ID_FWD, ID_SPEED, ID_AUDIO, ID_CC,
                 ID_PLAYLIST, ID_MUTE, ID_CAPTION_TOGGLE, ID_FULL, ID_SETTINGS,
                 ID_SEEK, ID_VOL, ID_STATUS, ID_TIME};
    setVis(g_barBg, BarShown());
    setVis(g_btnUpdate, BarShown() && upd);
    for (int id : ids) setVis(GetDlgItem(g_main, id), BarShown());
    if (BarShown() && g_barBg) {
        // Bar background above the video, controls above it.
        bool barBgRaised = false;
        if (childIndex(g_barBg) > childIndex(g_video)) {
            raise(g_barBg);
            barBgRaised = true;
        }
        if (barBgMoved || barBgRaised ||
            g_barDividerX[1] != prevDividerX)
            InvalidateRect(g_barBg, nullptr, FALSE);
        int bgIdx = childIndex(g_barBg);
        for (int id : ids) {
            HWND c = GetDlgItem(g_main, id);
            if (c && childIndex(c) > bgIdx) raise(c);
        }
        if (g_btnUpdate && upd && childIndex(g_btnUpdate) > bgIdx)
            raise(g_btnUpdate);
    }
    if (g_musicLabel && childIndex(g_musicLabel) > childIndex(g_video))
        raise(g_musicLabel);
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
        // v2.0.35: cover the transition like maximize/restore
        // (Enter/F/F11/double-click all land here). Without it
        // DWM stretched the windowed buffer into the fullscreen
        // area for 1-2 frames (measured 2463px -> 1920px).
        // Video area in fullscreen is the whole monitor (the
        // bar overlays it; auto-hide does not resize the area).
        {
            int areaW = mi.rcMonitor.right - mi.rcMonitor.left;
            int areaH = mi.rcMonitor.bottom - mi.rcMonitor.top;
            ActivateRestoreOverlay(areaW, areaH, true,
                                   mi.rcMonitor.left,
                                   mi.rcMonitor.top);
        }
        // Flag first (v2.0.32): WM_SIZE during SetWindowPos runs
        // Layout, and it must already compute the fullscreen
        // video height -- otherwise the video is first laid out
        // one bar-height short, then fitted by the Layout below.
        g_fullscreen = true;
        g_barVisible = true;
        SetWindowLongPtrW(g_main, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(g_main, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
        g_lastMouseMs = NowMs();
        GetCursorPos(&g_lastMousePos);
        g_playlistWasOpen = g_playlistWnd && IsWindowVisible(g_playlistWnd);
        if (g_playlistWasOpen) ShowWindow(g_playlistWnd, SW_HIDE);
    } else {
        // v2.0.35: cover the exit too (measured 812px ->
        // 1043px spread without it), grabbing before the
        // style/placement restore resizes anything.
        {
            int areaW = 0, areaH = 0;
            if (PredictFullscreenExitArea(areaW, areaH))
                ActivateRestoreOverlay(areaW, areaH);
        }
        // Flag first, same reason as entering fullscreen.
        g_fullscreen = false;
        g_barVisible = true;
        SetWindowLongPtrW(g_main, GWL_STYLE, g_savedStyle);
        SetWindowPlacement(g_main, &g_savedPlacement);
        SetWindowPos(g_main, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        SetCursorHidden(false);
        if (g_set.alwaysOnTop)
            SetWindowPos(g_main, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (g_playlistWasOpen && g_playlistWnd) {
            ShowWindow(g_playlistWnd, SW_SHOW);
            DockPlaylistToMain();
        }
        g_playlistWasOpen = false;
    }
    Layout();
}

static std::vector<std::wstring> OpenFilesDialog(bool subtitleOnly,
                                                 bool allowMulti = false) {
    std::vector<std::wstring> out;
    std::vector<wchar_t> buf(65536, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = subtitleOnly
        ? L"자막 파일\0*.srt;*.vtt;*.ass;*.ssa;*.smi\0모든 파일\0*.*\0"
        : L"미디어 파일\0*.m3u8;*.m3u;*.mp4;*.mkv;*.avi;*.mpg;*.mpeg;*.ts;*.m2ts;*.wmv;*.mov;*.webm;*.m4v;*.flv;*.vob;*.3gp;*.ogv;*.mp3;*.wav;*.ogg;*.flac;*.m4a;*.wma;*.mka\0모든 파일\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = (DWORD)buf.size();
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST |
                ((!subtitleOnly || allowMulti)
                     ? OFN_ALLOWMULTISELECT | OFN_EXPLORER
                     : 0);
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

// ---------- subtitle file translation (stage 4, v2.0.8) ----------
// Translates the selected text subtitle (embedded track or external
// file) with Chrome's built-in Translator API and saves the result as
// saved as <파일이름>.smi next to the media (no language suffix,
// v2.0.28; see DefaultSubtitlePath/ResolveSubtitleSavePath below)
// file, then selects it. Measured 2026-12-21 on this PC (Chrome 159,
// temp profile, http://127.0.0.1 page = secure context):
//  - Translator/LanguageDetector exist; availability en->ko/ja->ko is
//    "downloadable" before the language pack is fetched.
//  - create() without a user gesture throws NotAllowedError
//    ("Requires a user gesture when availability is \"downloadable\"");
//    CDP Runtime.evaluate with userGesture:true satisfies it, and the
//    monitor downloadprogress events report loaded 0..1.
//  - en->ko and ja->ko really translate on-device; 100 cues took
//    ~1.6s once the pack was present. LanguageDetector detected ja
//    with 0.998 confidence. Same-language create throws
//    NotSupportedError, so already-target subtitles are 안내'd instead.
//  - A brand-new profile reports isSecureContext=false and no
//    Translator for the first ~2s, then both appear: poll, don't fail
//    on the first check.
//  - In the GHOST window (alpha 0) the language-pack download never
//    progresses: downloadprogress stayed 0 and availability stayed
//    "downloadable" for minutes (measured 2026-12-21 in the real GUI,
//    en->ko). So translation does NOT run in the ghost audio page.
//    Instead a dedicated headless Chrome (--headless=new, own
//    ChromeTranslateProfile, no window at all) is launched per job
//    and closed afterwards; headless download took ~6s and the pack
//    persisted across restarts (availability "available" next run).
//    The ghost window and live caption are never touched.
// Image subtitles (PGS/VobSub) have no text and cannot be translated.
static void RefreshTracks();       // fwd (defined with playback)
static void SetStatusNote(const std::wstring& note);  // fwd (menus)
static void RefreshUi();           // fwd

struct SubCue {
    std::string timing;  // "00:00:01,000 --> 00:00:03,000"
    std::string text;    // plain text, tags stripped, lines joined
};
static bool IsImageSubCodec(const std::string& codec) {
    static const char* kImage[] = {"hdmv_pgs_subtitle", "dvd_subtitle",
                                   "dvb_subtitle", "xsub", "pgssub",
                                   "vobsub", "dvb_teletext"};
    for (auto c : kImage) if (codec == c) return true;
    return false;
}
static std::string BaseLangCode(std::string code) {
    for (auto& c : code) c = (char)tolower((unsigned char)c);
    size_t p = code.find('-');
    return p == std::string::npos ? code : code.substr(0, p);
}
static std::wstring LangLabelForTarget(const std::string& target) {
    for (int i = 0; i < kLangCount; i++)
        if (target == kLangOptions[i].targetCode) return kLangOptions[i].label;
    return Utf8ToWide(target);
}
// ISO 639-2 track language (mkv lang) -> Translator source code.
static std::string TrackLangToSource(const std::string& lang) {
    static const std::pair<const char*, const char*> kMap[] = {
        {"kor", "ko"}, {"eng", "en"}, {"jpn", "ja"}, {"zho", "zh-CN"},
        {"chi", "zh-CN"}, {"spa", "es"}, {"fra", "fr"}, {"fre", "fr"},
        {"deu", "de"}, {"ger", "de"}, {"ita", "it"}, {"por", "pt"},
        {"rus", "ru"}, {"vie", "vi"}, {"tha", "th"}, {"ind", "id"},
        {"ara", "ar"}, {"hin", "hi"}, {"nld", "nl"}, {"dut", "nl"},
        {"pol", "pl"}, {"tur", "tr"}, {"ukr", "uk"}};
    std::string l = BaseLangCode(lang);
    if (l.size() == 2) return l;
    for (auto& m : kMap) if (l == m.first) return m.second;
    return "";
}
static std::string StripSubTags(std::string s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '<') {
            size_t e = s.find('>', i);
            if (e != std::string::npos) { i = e; continue; }
        }
        if (s[i] == '{' && i + 1 < s.size() && s[i + 1] == '\\') {
            size_t e = s.find('}', i);
            if (e != std::string::npos) { i = e; continue; }
        }
        out += s[i];
    }
    // common entities
    auto repl = [&](const char* from, const char* to) {
        std::string f = from;
        size_t p = 0;
        while ((p = out.find(f, p)) != std::string::npos) {
            out.replace(p, f.size(), to);
            p += strlen(to);
        }
    };
    repl("&nbsp;", " ");
    repl("&amp;", "&");
    repl("&lt;", "<");
    repl("&gt;", ">");
    repl("&quot;", "\"");
    repl("&#39;", "'");
    // collapse whitespace
    std::string clean;
    bool lastSpace = true;
    for (char c : out) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!lastSpace) clean += ' ';
            lastSpace = true;
        } else {
            clean += c;
            lastSpace = false;
        }
    }
    while (!clean.empty() && clean.back() == ' ') clean.pop_back();
    return clean;
}
static bool CueNeedsTranslation(const std::string& text) {
    for (unsigned char c : text)
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80)
            return true;
    return false;
}
// Decode UTF-8 codepoints (invalid bytes skipped as 0xFFFD).
static std::vector<unsigned> Utf8Codepoints(const std::string& s) {
    std::vector<unsigned> out;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { out.push_back(c); i++; continue; }
        int len = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3
                  : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (!len || i + (size_t)len > s.size()) { i++; continue; }
        unsigned cp = c & (0x7F >> len);
        bool ok = true;
        for (int k = 1; k < len; k++) {
            unsigned char cc = (unsigned char)s[i + k];
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (ok) out.push_back(cp);
        i += (size_t)len;
    }
    return out;
}
static bool LooksAlreadyTarget(const std::vector<SubCue>& cues,
                               const std::string& target) {
    std::string base = BaseLangCode(target);
    long long hangul = 0, kana = 0, han = 0, latin = 0, letters = 0;
    for (auto& cue : cues) {
        for (unsigned cp : Utf8Codepoints(cue.text)) {
            bool isHangul = cp >= 0xAC00 && cp <= 0xD7A3;
            bool isKana = (cp >= 0x3040 && cp <= 0x30FF);
            bool isHan = cp >= 0x4E00 && cp <= 0x9FFF;
            bool isLatin = (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') ||
                           (cp >= 0xC0 && cp <= 0x24F);
            if (isHangul) hangul++;
            if (isKana) kana++;
            if (isHan) han++;
            if (isLatin) latin++;
            if (isHangul || isKana || isHan || isLatin) letters++;
        }
        if (letters > 4000) break;
    }
    if (letters < 10) return false;
    if (base == "ko") return hangul * 2 > letters;
    if (base == "ja") return (kana + han) * 2 > letters && kana > 0;
    if (base == "zh") return han * 2 > letters && kana == 0 && hangul == 0;
    if (base == "en") return latin * 10 > letters * 9 && hangul == 0 && kana == 0;
    return false;
}
static std::string ReadWholeFileUtf8(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return "";
    std::string s;
    char buf[65536];
    DWORD got = 0;
    while (s.size() < 32 * 1024 * 1024 &&
           ReadFile(f, buf, sizeof buf, &got, nullptr) && got > 0)
        s.append(buf, got);
    CloseHandle(f);
    if (s.size() >= 3 && (unsigned char)s[0] == 0xEF &&
        (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
        s.erase(0, 3);
    // Not valid UTF-8: assume CP949 (common for Korean .srt files).
    if (!s.empty() &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(),
                            (int)s.size(), nullptr, 0) == 0) {
        int n = MultiByteToWideChar(949, 0, s.data(), (int)s.size(),
                                    nullptr, 0);
        if (n > 0) {
            std::wstring w((size_t)n, L'\0');
            MultiByteToWideChar(949, 0, s.data(), (int)s.size(), w.data(), n);
            s = WideToUtf8(w);
        }
    }
    return s;
}
static std::vector<SubCue> ParseSrt(const std::string& content) {
    std::vector<SubCue> cues;
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= content.size()) {
        size_t eol = content.find('\n', pos);
        std::string line = content.substr(
            pos, eol == std::string::npos ? std::string::npos : eol - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    for (size_t i = 0; i < lines.size(); i++) {
        if (lines[i].find(" --> ") == std::string::npos) continue;
        SubCue cue;
        cue.timing = lines[i];
        std::string text;
        for (size_t k = i + 1; k < lines.size() && !lines[k].empty(); k++) {
            if (!text.empty()) text += " ";
            text += lines[k];
            i = k;
        }
        cue.text = StripSubTags(text);
        if (!cue.text.empty()) cues.push_back(cue);
    }
    return cues;
}
static bool WriteSrtFile(const std::wstring& path,
                         const std::vector<SubCue>& cues,
                         const std::vector<std::string>& texts) {
    std::string out = "\xEF\xBB\xBF";  // BOM: other players read Korean right
    for (size_t i = 0; i < cues.size(); i++) {
        out += std::to_string(i + 1) + "\r\n" + cues[i].timing + "\r\n" +
               texts[i] + "\r\n\r\n";
    }
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(f, out.data(), (DWORD)out.size(), &w, nullptr) &&
              w == out.size();
    CloseHandle(f);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

// ---- SAMI (.smi) subtitle writing ----
// SMI is the default generated/translated subtitle format (user,
// 2026-12-21); SRT stays selectable in settings. Encoding is UTF-8
// with BOM: CP949 cannot represent Japanese/Chinese/European whisper
// or translation output, while the BOM makes Korean Windows players
// (PotPlayer/Gom) and mpv/ffmpeg read the Korean text as UTF-8
// instead of guessing a legacy codepage (verified by reloading the
// file in mpv and via ffmpeg conversion in selftest).
static std::wstring SubFormatExt(const std::string& format) {
    return format == "srt" ? L".srt" : L".smi";
}
static bool ParseSrtTimingMs(const std::string& timing, long long& startMs,
                             long long& endMs) {
    int h1 = 0, m1 = 0, h2 = 0, m2 = 0;
    double s1 = 0, s2 = 0;
    char sep1 = 0, sep2 = 0;
    // "00:01:23,456 --> 00:01:25,000" (comma or dot before millis)
    if (sscanf_s(timing.c_str(), "%d:%d:%lf --> %d:%d:%lf", &h1, &m1, &s1,
                 &h2, &m2, &s2) != 6) {
        // sscanf %lf stops at the comma; parse the two halves manually.
        auto half = [](const std::string& t, long long& ms) {
            int h = 0, m = 0, sec = 0, milli = 0;
            char sep = 0;
            if (sscanf_s(t.c_str(), "%d:%d:%d%c%d", &h, &m, &sec, &sep, 1,
                         &milli) < 3)
                return false;
            ms = ((long long)h * 3600 + m * 60 + sec) * 1000 + milli;
            return true;
        };
        size_t arrow = timing.find("-->");
        if (arrow == std::string::npos) return false;
        return half(timing.substr(0, arrow), startMs) &&
               half(timing.substr(arrow + 3), endMs);
    }
    (void)sep1; (void)sep2;
    startMs = (long long)((h1 * 3600 + m1 * 60 + s1) * 1000 + 0.5);
    endMs = (long long)((h2 * 3600 + m2 * 60 + s2) * 1000 + 0.5);
    return true;
}
static std::string EscapeSamiText(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); i++) {
        char c = text[i];
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '\n') out += "<br>";
        else if (c != '\r') out += c;
    }
    return out;
}
// lang: BCP-47-ish code for the SAMI class ("ko", "en", "ja", ...);
// empty/unknown falls back to Korean class metadata (text is UTF-8
// either way, players display it regardless of the class name).
static bool WriteSmiFile(const std::wstring& path,
                         const std::vector<SubCue>& cues,
                         const std::vector<std::string>& texts,
                         const std::string& lang = "ko") {
    std::string base = lang.substr(0, 2);
    for (auto& c : base) c = (char)tolower((unsigned char)c);
    std::string cls = "KRCC", name = "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4",
                samiLang = "ko-KR";
    if (base == "en") { cls = "ENCC"; name = "English"; samiLang = "en-US"; }
    else if (base == "ja") { cls = "JACC"; name = "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"; samiLang = "ja-JP"; }
    else if (base == "zh") { cls = "ZHCC"; name = "\xE4\xB8\xAD\xE6\x96\x87"; samiLang = "zh-CN"; }
    std::string out = "\xEF\xBB\xBF";  // UTF-8 BOM (see header note)
    out += "<SAMI>\r\n<HEAD>\r\n<TITLE>EasyPlayer</TITLE>\r\n"
           "<STYLE TYPE=\"text/css\">\r\n<!--\r\n"
           "P { margin-left:2pt; margin-right:2pt; margin-bottom:1pt; "
           "margin-top:1pt; text-align:center; font-size:20pt; "
           "font-family:\"Malgun Gothic\",sans-serif; font-weight:bold; "
           "color:#FFFFFF; }\r\n." +
           cls + " { Name:" + name + "; lang:" + samiLang +
           "; SAMIType:CC; }\r\n-->\r\n</STYLE>\r\n</HEAD>\r\n<BODY>\r\n";
    long long lastEnd = 0;
    for (size_t i = 0; i < cues.size() && i < texts.size(); i++) {
        long long startMs = 0, endMs = 0;
        if (!ParseSrtTimingMs(cues[i].timing, startMs, endMs)) continue;
        if (texts[i].empty()) continue;
        out += "<SYNC Start=" + std::to_string(startMs) + "><P Class=" +
               cls + ">" + EscapeSamiText(texts[i]) + "\r\n";
        // Blank cue at the end time so the line disappears (SAMi has
        // no explicit end; the next SYNC replaces the text).
        long long nextStart = -1;
        for (size_t k = i + 1; k < cues.size(); k++) {
            long long ns = 0, ne = 0;
            if (ParseSrtTimingMs(cues[k].timing, ns, ne) &&
                k < texts.size() && !texts[k].empty()) {
                nextStart = ns;
                break;
            }
        }
        if (endMs > startMs && (nextStart < 0 || endMs < nextStart))
            out += "<SYNC Start=" + std::to_string(endMs) + "><P Class=" +
                   cls + ">&nbsp;\r\n";
        lastEnd = std::max(lastEnd, endMs);
    }
    (void)lastEnd;
    out += "</BODY>\r\n</SAMI>\r\n";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(f, out.data(), (DWORD)out.size(), &w, nullptr) &&
              w == out.size();
    CloseHandle(f);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}
// Write cues in the format implied by the output extension (.smi ->
// SAMI, anything else -> SRT), so CLI output names keep working.
static bool WriteSubtitleFile(const std::wstring& path,
                              const std::vector<SubCue>& cues,
                              const std::vector<std::string>& texts,
                              const std::string& lang = "ko") {
    std::wstring low = path;
    for (auto& c : low) c = (wchar_t)towlower(c);
    if (low.size() >= 4 && low.compare(low.size() - 4, 4, L".smi") == 0)
        return WriteSmiFile(path, cues, texts, lang);
    return WriteSrtFile(path, cues, texts);
}
static std::wstring FfmpegPath() {
    std::wstring p = ExeDir() + L"\\ffmpeg.exe";
    return FileExists(p) ? p : std::wstring(L"ffmpeg.exe");
}
static std::wstring QuoteArg(const std::wstring& a) {
    return L"\"" + a + L"\"";
}
// Run ffmpeg hidden, wait (with timeout), return exit code or -1.
// stderrText optionally receives captured stderr (stream listing).
static int RunFfmpeg(const std::wstring& args, DWORD timeoutMs,
                     std::string* stderrText = nullptr) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (stderrText && !CreatePipe(&rd, &wr, &sa, 0)) return -1;
    if (rd) SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = nul;
    si.hStdError = stderrText ? wr : nul;
    si.hStdInput = nul;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = QuoteArg(FfmpegPath()) + L" -hide_banner -nostdin " + args;
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (wr) CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        if (rd) CloseHandle(rd);
        return -1;
    }
    std::string captured;
    std::thread reader;
    if (rd) {
        reader = std::thread([&]() {
            char buf[8192];
            DWORD got = 0;
            while (ReadFile(rd, buf, sizeof buf, &got, nullptr) && got > 0) {
                if (captured.size() < 1024 * 1024) captured.append(buf, got);
            }
        });
    }
    DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    if (wait != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
    if (reader.joinable()) reader.join();
    if (rd) CloseHandle(rd);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (stderrText) *stderrText = captured;
    return wait == WAIT_OBJECT_0 ? (int)code : -1;
}
static std::wstring TempSrtPath() {
    wchar_t dir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, dir);
    return std::wstring(dir) + L"easyplayer-subtranslate-" +
           std::to_wstring(GetCurrentProcessId()) + L".srt";
}
// Convert an external subtitle file (.vtt/.ass/.ssa/.smi) or an embedded
// stream (mediaPath + ffmpeg stream index) to a temp .srt via ffmpeg.
static bool ConvertSubToSrt(const std::wstring& input, int ffStreamIndex,
                            const std::wstring& outSrt) {
    std::wstring args = L"-loglevel error -y -i " + QuoteArg(input);
    if (ffStreamIndex >= 0)
        args += L" -map 0:" + std::to_wstring(ffStreamIndex);
    args += L" -c:s srt " + QuoteArg(outSrt);
    return RunFfmpeg(args, 120000) == 0 && FileExists(outSrt);
}

// ---- subtitle file helpers (batch translate / edited save) ----
static bool IsSubtitleFile(const std::wstring& path) {
    std::wstring e = FileExtLower(path);
    return e == L".srt" || e == L".vtt" || e == L".ass" || e == L".ssa" ||
           e == L".smi";
}
// Load cues from a subtitle file (.srt parsed directly, the rest via
// ffmpeg conversion). Empty result = unreadable / no text cues.
static std::vector<SubCue> LoadSubtitleFileCues(const std::wstring& path) {
    if (FileExtLower(path) == L".srt")
        return ParseSrt(ReadWholeFileUtf8(path));
    std::wstring tmp = TempSrtPath();
    std::vector<SubCue> cues;
    if (ConvertSubToSrt(path, -1, tmp))
        cues = ParseSrt(ReadWholeFileUtf8(tmp));
    DeleteFileW(tmp.c_str());
    return cues;
}
static std::string FormatSrtTiming(long long startMs, long long endMs) {
    auto fmt = [](long long ms) {
        if (ms < 0) ms = 0;
        char b[32];
        snprintf(b, sizeof b, "%02lld:%02lld:%02lld,%03lld",
                 ms / 3600000, (ms / 60000) % 60, (ms / 1000) % 60,
                 ms % 1000);
        return std::string(b);
    };
    return fmt(startMs) + " --> " + fmt(endMs);
}
// Bake the subtitle delay into the cue timings (positive delay =
// subtitle shows later, same meaning as mpv sub-delay). Times are
// clamped at 0 and every cue keeps a positive duration.
static std::vector<SubCue> ShiftCues(const std::vector<SubCue>& cues,
                                     long long delayMs) {
    std::vector<SubCue> out = cues;
    if (delayMs == 0) return out;
    for (auto& cue : out) {
        long long startMs = 0, endMs = 0;
        if (!ParseSrtTimingMs(cue.timing, startMs, endMs)) continue;
        startMs = std::max(0LL, startMs + delayMs);
        endMs = std::max(startMs + 100, endMs + delayMs);
        cue.timing = FormatSrtTiming(startMs, endMs);
    }
    return out;
}
// Editor: replace one cue's text (empty text keeps the old line so a
// stray clear cannot silently drop a cue from the saved file).
static bool ApplyCueEdit(std::vector<SubCue>& cues, size_t index,
                         const std::string& text) {
    if (index >= cues.size()) return false;
    std::string clean = StripSubTags(text);
    if (clean.empty()) return false;
    cues[index].text = clean;
    return true;
}
// Write cues (their own texts) with the delay baked in. The output
// extension picks SMI/SRT (WriteSubtitleFile); lang is the SAMI class.
static bool SaveEditedSubtitleFile(const std::wstring& path,
                                   const std::vector<SubCue>& cues,
                                   long long delayMs,
                                   const std::string& lang = "ko") {
    std::vector<SubCue> shifted = ShiftCues(cues, delayMs);
    std::vector<std::string> texts;
    texts.reserve(shifted.size());
    for (auto& cue : shifted) texts.push_back(cue.text);
    return WriteSubtitleFile(path, shifted, texts, lang);
}
// Subtitle files under a folder (recursive, natural name order) for
// 폴더 일괄 번역. Capped so a drive root cannot queue forever.
static std::vector<std::wstring> CollectSubtitleFiles(
    const std::wstring& folder) {
    std::vector<std::wstring> out;
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(
        std::filesystem::path(folder),
        std::filesystem::directory_options::skip_permission_denied, ec);
    std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        if (out.size() >= 500) break;
        std::error_code ec2;
        if (!it->is_regular_file(ec2)) continue;
        std::wstring path = it->path().wstring();
        if (IsSubtitleFile(path)) out.push_back(path);
    }
    std::sort(out.begin(), out.end(),
              [](const std::wstring& a, const std::wstring& b) {
                  return StrCmpLogicalW(a.c_str(), b.c_str()) < 0;
              });
    return out;
}

// Default subtitle save name (v2.0.28, user: "자막을 저장하면,
// 파일이름.smi 이런식으로 저장되어야지. 왜 한국어라고 ko가 붙냐"):
// <파일이름>.<ext> next to the media/source file, ext from the
// subtitle format setting (SMI by default). NO language suffix
// (.ko.smi), NO avoidance suffix (.translated/.whisper) is ever
// added by us. When that name is already taken the user is asked
// (ResolveSubtitleSavePath): overwrite it, save under a different
// name they pick, or cancel. The same rule covers extraction,
// translation (single/batch), and edited-subtitle saving.
static std::wstring DefaultSubtitlePath(const std::wstring& mediaPath,
                                        const std::string& format = "") {
    std::wstring ext =
        SubFormatExt(format.empty() ? g_set.subFileFormat : format);
    return DirName(mediaPath) + L"\\" + StemName(mediaPath) + ext;
}
// Kept name for the translation call sites; target/source no longer
// affect the name (no .ko, no .translated avoidance, v2.0.28).
static std::wstring TranslatedSubPath(const std::wstring& mediaPath,
                                      const std::string& /*target*/,
                                      const std::wstring& /*sourceSubPath*/,
                                      const std::string& format = "") {
    return DefaultSubtitlePath(mediaPath, format);
}
static bool PickSaveSubtitlePath(HWND owner,
                                 const std::wstring& defaultName,
                                 std::wstring& outPath,
                                 const std::wstring& initialDir = L"");
// Decide the actual save path for a default name, on the UI thread
// BEFORE a long job starts. No existing file: the default name as
// is. Existing file (or forceAsk for a name another queued file
// will also save to): ask — 예 = overwrite that exact name,
// 아니오 = pick a different name in the save dialog, 취소 = do not
// save (for a queue, that file only is skipped). Returns false on
// cancel. In selftest no modal is shown and an existing file is
// never overwritten (returns false), so tests can assert the
// no-silent-overwrite half; the dialog itself is user-verified.
static bool ResolveSubtitleSavePath(HWND owner,
                                    const std::wstring& defaultPath,
                                    std::wstring& outPath,
                                    bool forceAsk = false) {
    outPath = defaultPath;
    if (!forceAsk && !FileExists(defaultPath)) return true;
    if (g_selfTest) return false;
    std::wstring msg =
        L"저장할 자막 파일이 이미 있습니다.\n" + defaultPath +
        L"\n\n예: 이 파일을 덮어쓰기\n"
        L"아니오: 다른 이름으로 저장 (이름 고르기)\n"
        L"취소: 저장하지 않음 (여러 파일이면 이 파일만 건너뜀)";
    int r = MessageBoxW(owner ? owner : g_main, msg.c_str(),
                        L"EasyPlayer — 자막 저장",
                        MB_YESNOCANCEL | MB_ICONQUESTION |
                            MB_DEFBUTTON3);
    if (r == IDYES) return true;
    if (r == IDNO)
        return PickSaveSubtitlePath(owner, BaseName(defaultPath),
                                    outPath, DirName(defaultPath));
    return false;
}

// ---- Chrome Translator API session over CDP ----
struct SubTranslateJob {
    // input
    std::vector<SubCue> cues;
    std::wstring outputPath;    // final subtitle file (.smi/.srt)
    std::wstring mediaPath;     // for applying / fallback naming
    std::string sourceSetting = "auto";  // "auto" or lang code
    std::string target = "ko";
    std::string trackLangHint;  // mapped source code or ""
    int fileGen = 0;
    std::atomic<bool> cancel{false};
    bool keepChromeAlive = false;  // batch: reuse headless Chrome next file
    std::function<void(int, const std::wstring&)> progress;  // percent, text
    // output
    int state = 0;  // 0 running, 1 done, 2 cancelled, 3 error, 4 already-target
    std::wstring message;       // error / 안내 / saved path note
    std::wstring savedPath;
    std::string detectedSource;
    int translatedCount = 0;
    bool downloadStuck = false;  // pack download at 0% for 45s+
};
static void JobProgress(SubTranslateJob& job, int percent,
                        const std::wstring& text) {
    if (job.progress) job.progress(percent, text);
}
// Dedicated headless Chrome for translation (see header comment: the
// ghost window's language-pack download never progresses). Own
// profile so packs persist and the caption profile is untouched.
static std::wstring TranslateProfileDir() {
    if (g_multiInstance)
        return AppDataDir() + L"\\ChromeTranslateProfile-" +
               std::to_wstring(GetCurrentProcessId());
    return AppDataDir() + L"\\ChromeTranslateProfile";
}
static bool LaunchHeadlessTranslateChrome(std::wstring& err) {
    std::wstring chrome = FindChrome();
    if (chrome.empty()) { err = L"Google Chrome을 찾을 수 없음"; return false; }
    SHCreateDirectoryExW(nullptr, TranslateProfileDir().c_str(), nullptr);
    char url[256];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/translate-page?token=%s",
             g_port, g_token.c_str());
    std::wstring cmd = L"\"" + chrome + L"\" --headless=new" +
        L" --user-data-dir=\"" + TranslateProfileDir() + L"\"" +
        L" --remote-debugging-port=0"
        L" --no-first-run --no-default-browser-check " +
        Utf8ToWide(url);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        err = L"Chrome 실행 실패";
        return false;
    }
    AssignChromeToJob(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
static void CloseHeadlessTranslateChrome(int port) {
    std::string ver;
    if (!CdpHttp(port, "GET", "/json/version", ver)) return;
    size_t p = ver.find("/devtools/browser/");
    size_t e = p == std::string::npos ? p : ver.find('"', p);
    if (p == std::string::npos || e == std::string::npos) return;
    CdpWs ws;
    if (ws.Open(port, ver.substr(p, e - p))) {
        int nextId = 1;
        CdpCall(ws, nextId, "Browser.close", "{}");
    }
    // Browser.close is asynchronous: the profile stays locked while
    // Chrome shuts down, so an immediate relaunch (batch translation
    // runs jobs back to back) forwards to the dying instance and no
    // new instance ever starts (measured 2026-12-21: second batch
    // file failed). Wait until the DevTools port stops answering.
    for (int i = 0; i < 40; i++) {
        std::string v;
        if (!CdpHttp(port, "GET", "/json/version", v, 500)) break;
        Sleep(200);
    }
}
// Find the translate-page target in the headless instance, creating a
// background tab for it if the initial page is gone.
static std::string FindTranslateTarget(int port) {
    std::string list;
    if (!CdpHttp(port, "GET", "/json/list", list)) return "";
    std::string id = CdpTargetId(list, "translate-page");
    if (!id.empty()) return id;
    std::string ver;
    if (!CdpHttp(port, "GET", "/json/version", ver)) return "";
    size_t p = ver.find("/devtools/browser/");
    if (p == std::string::npos) return "";
    size_t e = ver.find('"', p);
    if (e == std::string::npos) return "";
    CdpWs ws;
    if (!ws.Open(port, ver.substr(p, e - p))) return "";
    int nextId = 1;
    std::string url = "http://127.0.0.1:" + std::to_string(g_port) +
                      "/translate-page?token=" + g_token;
    std::string resp = CdpCall(
        ws, nextId, "Target.createTarget",
        "{\"url\":\"" + url + "\",\"background\":true}");
    size_t tp = resp.find("\"targetId\":\"");
    if (tp == std::string::npos) return "";
    tp += 12;
    size_t te = resp.find('"', tp);
    return te == std::string::npos ? "" : resp.substr(tp, te - tp);
}
static int EnsureTranslateDevToolsPort(SubTranslateJob& job) {
    for (int i = 0; i < 75; i++) {
        if (job.cancel) return 0;
        int port = ReadDevToolsPort(TranslateProfileDir());
        std::string ver;
        if (port != 0 && CdpHttp(port, "GET", "/json/version", ver, 700) &&
            ver.find("webSocketDebuggerUrl") != std::string::npos &&
            !FindTranslateTarget(port).empty())
            return port;
        // Launch, and relaunch every ~4s while it is still not up: a
        // launch that forwarded to a shutting-down instance (profile
        // lock) exits without starting anything.
        if (i % 20 == 3) {
            std::wstring err;
            if (!LaunchHeadlessTranslateChrome(err)) {
                job.message = err;
                return 0;
            }
        }
        Sleep(200);
    }
    return 0;
}
// Poll a JS state object (window.__epDet / __epTr) until done/error.
static bool PollJsState(CdpWs& ws, int& nextId, const char* varName,
                        SubTranslateJob& job, DWORD timeoutMs,
                        const std::wstring& waitLabel, std::string& stateJson) {
    long long start = NowMs();
    std::string expr = std::string("JSON.stringify(window.") + varName +
                       "||{state:'missing'})";
    int lastPct = -1;
    while (NowMs() - start < (long long)timeoutMs) {
        if (job.cancel) return false;
        std::string v;
        if (CdpEval(ws, nextId, expr, v, true) < 0) {
            job.message = L"크롬과의 연결이 끊겼습니다.";
            return false;
        }
        stateJson = v;
        std::string state = JsonStr(v, "state");
        if (state == "done") return true;
        if (state == "error") {
            job.message = Utf8ToWide(JsonStr(v, "error"));
            return false;
        }
        double prog = JsonNum(v, "progress", 0);
        int pct = (int)(prog * 100);
        // A healthy pack download reports progress within seconds
        // (measured). Exactly 0% for 45s means the profile's download
        // state is wedged (measured 2026-12-21: create() never
        // resolved and availability stayed "downloadable" for
        // minutes, across restarts, until the profile was reset).
        // Bail out so the caller can reset the profile and retry.
        if (pct == 0 && NowMs() - start > 45000) {
            job.downloadStuck = true;
            job.message = waitLabel + L" 멈춤 (0%에서 진행 없음)";
            return false;
        }
        if (pct != lastPct) {
            lastPct = pct;
            JobProgress(job, pct,
                        waitLabel + L" " + std::to_wstring(pct) + L"%");
        }
        Sleep(250);
    }
    job.message = waitLabel + L" 시간이 초과됐습니다.";
    return false;
}
static bool RunSubTranslateJobOnce(SubTranslateJob& job) {
    job.state = 3;
    if (job.cues.empty()) {
        job.message = L"번역할 자막 줄이 없습니다.";
        return false;
    }
    std::string target = SanitizeLangCode(job.target, "ko");
    // Already in the target language (script heuristic first: cheap and
    // avoids a same-language Translator create error).
    if (LooksAlreadyTarget(job.cues, target)) {
        job.state = 4;
        job.message = L"이미 " + LangLabelForTarget(target) +
                      L" 자막이라 번역하지 않았습니다.";
        return false;
    }
    std::string source = job.sourceSetting;
    if (source != "auto") {
        source = SanitizeLangCode(source, "auto");
        if (BaseLangCode(source) == BaseLangCode(target)) {
            job.state = 4;
            job.message = L"원본 언어와 번역 대상 언어가 같아 번역하지 않았습니다.";
            return false;
        }
    }
    JobProgress(job, 0, L"크롬 번역 준비 중…");
    int port = EnsureTranslateDevToolsPort(job);
    if (job.cancel) { job.state = 2; return false; }
    if (port == 0) {
        if (job.message.empty())
            job.message = L"번역용 크롬을 시작하지 못했습니다. "
                          L"Google Chrome이 설치돼 있는지 확인해주세요.";
        return false;
    }
    // The headless instance is ours alone: close it when the job ends
    // (language packs persist in its profile for the next job).
    // Batch translation keeps the headless Chrome alive between
    // files (v2.0.21): relaunching + pack checks cost ~15s per file
    // measured, translation itself is under a second for 20 cues.
    struct HeadlessCloser {
        int port;
        bool keepAlive;
        ~HeadlessCloser() {
            if (!keepAlive) CloseHeadlessTranslateChrome(port);
        }
    } headlessCloser{port, job.keepChromeAlive};
    std::string targetId = FindTranslateTarget(port);
    if (targetId.empty()) {
        job.message = L"크롬 번역 페이지를 열지 못했습니다.";
        return false;
    }
    CdpWs ws;
    if (!ws.Open(port, "/devtools/page/" + targetId, 30000)) {
        job.message = L"크롬 번역 페이지에 연결하지 못했습니다.";
        return false;
    }
    int nextId = 1;
    // Wait for the API (fresh profiles need ~2s, measured).
    bool apiReady = false;
    std::string apiState;
    for (int i = 0; i < 50 && !apiReady; i++) {
        if (job.cancel) { job.state = 2; return false; }
        std::string v;
        if (CdpEval(ws, nextId,
                    "JSON.stringify({secure:isSecureContext,"
                    "t:typeof Translator,d:typeof LanguageDetector})",
                    v, true) > 0) {
            apiState = v;
            apiReady = v.find("\"t\":\"function\"") != std::string::npos;
        }
        if (!apiReady) Sleep(200);
    }
    if (!apiReady) {
        job.message = L"이 크롬에서는 내장 번역(Translator API)을 쓸 수 "
                      L"없습니다. 크롬을 최신 버전으로 업데이트한 뒤 "
                      L"다시 시도해주세요. (" +
                      Utf8ToWide(apiState) + L")";
        return false;
    }
    // Source language: setting, or LanguageDetector on a text sample.
    if (source == "auto") {
        std::string sample;
        for (auto& cue : job.cues) {
            if (!sample.empty()) sample += " ";
            sample += cue.text;
            if (sample.size() > 1500) break;
        }
        JobProgress(job, 0, L"자막 언어 감지 중…");
        std::string js =
            "(()=>{window.__epDet={state:'working',progress:0};"
            "(async()=>{try{"
            "if(!window.__epDetector){"
            "window.__epDetector=await LanguageDetector.create({monitor(m){"
            "m.addEventListener('downloadprogress',e=>{"
            "window.__epDet.progress=e.loaded;});}});}"
            "const d=window.__epDetector;"
            "const r=await d.detect(" +
            std::string("\"") + JsonEscape(sample) + "\"" +
            ");const top=r&&r[0]?r[0]:{};"
            "window.__epDet={state:'done',progress:1,"
            "lang:top.detectedLanguage||'und',"
            "conf:top.confidence||0};"
            "}catch(e){window.__epDet={state:'error',"
            "error:e.name+': '+e.message};}})();return 'started';})()";
        std::string v;
        bool detected = false;
        if (CdpEval(ws, nextId, js, v, true) > 0 && v == "started") {
            std::string stateJson;
            if (PollJsState(ws, nextId, "__epDet", job, 180000,
                            L"언어 감지 언어 팩 다운로드 중…", stateJson)) {
                std::string lang = JsonStr(stateJson, "lang");
                double conf = JsonNum(stateJson, "conf", 0);
                if (!lang.empty() && lang != "und" && conf > 0.3) {
                    source = lang;
                    detected = true;
                }
            } else if (job.cancel) {
                job.state = 2;
                return false;
            }
        }
        if (!detected) {
            if (!job.trackLangHint.empty()) {
                source = job.trackLangHint;
            } else {
                job.message =
                    L"자막 언어를 자동으로 감지하지 못했습니다. 설정 > 자막에서 "
                    L"원본 언어를 직접 골라주세요." +
                    (job.message.empty() ? L"" : L" (" + job.message + L")");
                return false;
            }
        }
        job.detectedSource = source;
        if (BaseLangCode(source) == BaseLangCode(target)) {
            job.state = 4;
            job.message = L"이미 " + LangLabelForTarget(target) +
                          L" 자막이라 번역하지 않았습니다.";
            return false;
        }
    }
    // Create the translator (downloads the language pack on first use).
    JobProgress(job, 0,
                L"번역 준비 중 (" + Utf8ToWide(source) + L" → " +
                    Utf8ToWide(target) + L")…");
    {
        std::string js =
            "(()=>{window.__epTr={state:'working',progress:0};"
            "(async()=>{try{"
            "if(window.__epTranslator&&window.__epTranslatorKey==='" +
            SanitizeLangCode(source, "en") + "->" + target +
            "'){window.__epTr={state:'done',progress:1};return;}"
            "const avail=await Translator.availability({sourceLanguage:'" +
            SanitizeLangCode(source, "en") + "',targetLanguage:'" + target +
            "'});"
            "if(avail==='unavailable'){window.__epTr={state:'error',"
            "error:'unavailable:'+avail};return;}"
            "const t=await Translator.create({sourceLanguage:'" +
            SanitizeLangCode(source, "en") + "',targetLanguage:'" + target +
            "',monitor(m){m.addEventListener('downloadprogress',e=>{"
            "window.__epTr.progress=e.loaded;});}});"
            "window.__epTranslator=t;"
            "window.__epTranslatorKey='" +
            SanitizeLangCode(source, "en") + "->" + target + "';"
            "window.__epTr={state:'done',progress:1};"
            "}catch(e){window.__epTr={state:'error',"
            "error:e.name+': '+e.message};}})();return 'started';})()";
        std::string v;
        if (CdpEval(ws, nextId, js, v, true) <= 0 || v != "started") {
            job.message = L"크롬 번역기를 시작하지 못했습니다.";
            return false;
        }
        std::string stateJson;
        if (!PollJsState(ws, nextId, "__epTr", job, 300000,
                         L"번역 언어 팩 다운로드 중…", stateJson)) {
            if (job.cancel) { job.state = 2; return false; }
            if (job.message.rfind(L"unavailable", 0) == 0)
                job.message = L"크롬 내장 번역이 " + Utf8ToWide(source) +
                              L" → " + Utf8ToWide(target) +
                              L" 번역을 지원하지 않습니다.";
            else
                job.message = L"번역 언어 팩을 준비하지 못했습니다. (" +
                              job.message + L")";
            return false;
        }
    }
    // Translate in chunks so progress/cancel stay responsive.
    std::vector<std::string> texts(job.cues.size());
    std::vector<size_t> todo;
    for (size_t i = 0; i < job.cues.size(); i++) {
        texts[i] = job.cues[i].text;
        if (CueNeedsTranslation(job.cues[i].text)) todo.push_back(i);
    }
    const size_t kChunk = 25;
    size_t done = 0;
    for (size_t begin = 0; begin < todo.size(); begin += kChunk) {
        if (job.cancel) { job.state = 2; return false; }
        size_t end = std::min(todo.size(), begin + kChunk);
        std::string arr = "[";
        for (size_t k = begin; k < end; k++) {
            if (k > begin) arr += ",";
            arr += "\"" + JsonEscape(job.cues[todo[k]].text) + "\"";
        }
        arr += "]";
        std::string js =
            "(async()=>{try{const lines=" + arr +
            ";let out=[];for(const l of lines)"
            "out.push(await window.__epTranslator.translate(l));"
            "return JSON.stringify({ok:true,out:out});}"
            "catch(e){return JSON.stringify({ok:false,"
            "error:e.name+': '+e.message});}})()";
        std::string v;
        if (CdpEval(ws, nextId, js, v, true) <= 0) {
            job.message = L"번역 중 크롬과의 연결이 끊겼습니다.";
            return false;
        }
        if (v.find("\"ok\":true") == std::string::npos) {
            job.message = L"번역에 실패했습니다. (" +
                          Utf8ToWide(JsonStr(v, "error")) + L")";
            return false;
        }
        // Parse the "out" string array.
        size_t p = v.find("\"out\":[");
        if (p == std::string::npos) {
            job.message = L"번역 결과를 읽지 못했습니다.";
            return false;
        }
        std::vector<std::string> out;
        size_t i = p + 7;
        while (i < v.size() && v[i] != ']') {
            if (v[i] != '"') { i++; continue; }
            std::string raw;
            i++;
            while (i < v.size()) {
                if (v[i] == '\\' && i + 1 < v.size()) {
                    raw += v[i];
                    raw += v[i + 1];
                    i += 2;
                    continue;
                }
                if (v[i] == '"') { i++; break; }
                raw += v[i++];
            }
            out.push_back(JsonUnescape(raw));
        }
        if (out.size() != end - begin) {
            job.message = L"번역 결과 개수가 맞지 않습니다.";
            return false;
        }
        for (size_t k = begin; k < end; k++) {
            std::string t = StripSubTags(out[k - begin]);
            if (!t.empty()) texts[todo[k]] = t;
        }
        done = end;
        job.translatedCount = (int)done;
        int pct = todo.empty() ? 100 : (int)(done * 100 / todo.size());
        JobProgress(job, pct,
                    L"자막 번역 중… " + std::to_wstring(done) + L"/" +
                        std::to_wstring(todo.size()) + L"줄 (" +
                        std::to_wstring(pct) + L"%)");
    }
    if (job.cancel) { job.state = 2; return false; }
    // Save next to the media file; fall back to AppData when the media
    // folder is not writable (read-only drive, etc.).
    std::wstring outPath = job.outputPath;
    if (!WriteSubtitleFile(outPath, job.cues, texts, job.target)) {
        std::wstring dir = AppDataDir() + L"\\translated";
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        outPath = dir + L"\\" + BaseName(job.outputPath);
        if (!WriteSubtitleFile(outPath, job.cues, texts, job.target)) {
            job.message = L"번역 자막 파일을 저장하지 못했습니다: " +
                          job.outputPath;
            return false;
        }
    }
    job.savedPath = outPath;
    job.state = 1;
    job.message = L"번역 자막 저장: " + outPath;
    JobProgress(job, 100, job.message);
    return true;
}

// Run the job; if the language-pack download wedges at 0% (corrupt
// download state in our dedicated translate profile, measured
// 2026-12-21), reset that profile and retry once instead of leaving
// the user with a permanently stuck download.
static bool RunSubTranslateJob(SubTranslateJob& job) {
    if (RunSubTranslateJobOnce(job)) return true;
    if (!job.downloadStuck || job.cancel) return false;
    JobProgress(job, 0,
                L"언어 팩 다운로드가 멈춰 번역 프로필을 초기화하고 "
                L"다시 시도합니다…");
    Sleep(1500);  // let the headless Chrome finish closing
    std::wstring dir = TranslateProfileDir();
    if (dir.find(L"ChromeTranslateProfile") != std::wstring::npos) {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(dir), ec);
    }
    job.downloadStuck = false;
    job.message.clear();
    job.state = 0;
    return RunSubTranslateJobOnce(job);
}

// ---- GUI: progress dialog + start from menu/settings ----
static std::atomic<bool> g_subTranslating{false};
extern std::atomic<bool> g_whisperRunning;  // defined with whisper UI
struct SubTranslateUi {
    SubTranslateJob job;
    HWND dlg = nullptr;
    HWND label = nullptr;
    HWND bar = nullptr;
    HWND hideBtn = nullptr;
    HWND cancelBtn = nullptr;
    HFONT font = nullptr;
    std::thread worker;
    std::mutex mu;
    int percent = 0;
    std::wstring text;
    bool finished = false;
    bool summaryShown = false;
};
static SubTranslateUi* g_subUi = nullptr;
static std::shared_ptr<SubTranslateUi> g_subUiPtr;
static void FinishSubTranslateUi(SubTranslateUi& ui);  // fwd
static const Track* SelectedSubTrack() {
    for (auto& t : g_tracks)
        if (t.type == "sub" && t.selected) return &t;
    return nullptr;
}
// Menu/settings label + enabled state for the translate item.
static void SubTranslateMenuState(std::wstring& label, bool& enabled) {
    std::wstring targetLabel = LangLabelForTarget(g_set.translateLang);
    label = L"자막 " + targetLabel + L"로 번역";
    enabled = false;
    if (g_subTranslating) {
        label += L" (번역 중…)";
        return;
    }
    const Track* t = SelectedSubTrack();
    if (!t) {
        label += L" (선택된 자막 없음)";
        return;
    }
    if (IsImageSubCodec(t->codec)) {
        label = L"자막 번역 (이미지 자막은 번역 불가)";
        return;
    }
    enabled = true;
}
static LRESULT CALLBACK SubTranslateProc(HWND hwnd, UINT msg, WPARAM wp,
                                         LPARAM lp) {
    SubTranslateUi* ui = g_subUi;
    switch (msg) {
    EP_DLG_CTLCOLOR_CASES
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (!ui) return 0;
        if (id == ID_PROGRESS_HIDE) {
            ShowWindow(hwnd, SW_HIDE);
            SetStatusNote(L"자막 번역은 계속 진행 중입니다. 자막 메뉴의 "
                          L"'번역 진행 창 다시 열기'로 볼 수 있습니다.");
        } else if (id == IDCANCEL) {
            if (ui->summaryShown) {
                DestroyWindow(hwnd);
            } else {
                ui->job.cancel = true;
                if (ui->label) SetWindowTextW(ui->label, L"취소 중…");
                EnableWindow(GetDlgItem(hwnd, IDCANCEL), FALSE);
            }
        }
        return 0;
    }
    case WM_CLOSE:
        // X hides, it does not cancel (v2.0.18). 취소 is the cancel.
        if (ui && !ui->summaryShown) {
            ShowWindow(hwnd, SW_HIDE);
            SetStatusNote(L"자막 번역은 계속 진행 중입니다. 자막 메뉴의 "
                          L"'번역 진행 창 다시 열기'로 볼 수 있습니다.");
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_APP_SUBTRANSLATE: {
        if (!ui) return 0;
        int pct;
        std::wstring text;
        bool finished;
        {
            std::lock_guard<std::mutex> lk(ui->mu);
            pct = ui->percent;
            text = ui->text;
            finished = ui->finished;
        }
        if (ui->bar) SendMessageW(ui->bar, PBM_SETPOS, pct, 0);
        if (ui->label && !text.empty() && !ui->summaryShown)
            SetWindowTextW(ui->label, text.c_str());
        if (finished && !ui->summaryShown) FinishSubTranslateUi(*ui);
        return 0;
    }
    case WM_DESTROY:
        if (g_progressWnd == hwnd) g_progressWnd = nullptr;
        if (ui) {
            if (ui->font) DeleteObject(ui->font);
            ui->dlg = nullptr;
        }
        g_subUi = nullptr;
        g_subUiPtr.reset();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
// Pre-check + collect cues on the UI thread (ffmpeg extraction may take
// a moment; the progress dialog is already up by then in the caller
// flow below, so this runs inside the worker instead). Returns "" on
// success or an 안내 message.
static std::wstring PrepareSubTranslateJob(
    SubTranslateJob& job, const Track& track,
    const std::wstring& mediaPath,
    const std::wstring& chosenOutputPath = L"") {
    job.mediaPath = mediaPath;
    job.target = g_set.translateLang;
    job.sourceSetting = g_set.subTranslateSource;
    job.trackLangHint = TrackLangToSource(track.lang);
    job.fileGen = g_fileGen;
    std::wstring sourceSubPath;
    std::vector<SubCue> cues;
    if (track.external) {
        sourceSubPath = Utf8ToWide(track.externalFilename);
        if (sourceSubPath.empty() || !FileExists(sourceSubPath))
            return L"외부 자막 파일을 찾을 수 없습니다: " + sourceSubPath;
        JobProgress(job, 0, L"자막 파일 읽는 중…");
        if (FileExtLower(sourceSubPath) == L".srt") {
            cues = ParseSrt(ReadWholeFileUtf8(sourceSubPath));
        } else {
            std::wstring tmp = TempSrtPath();
            if (!ConvertSubToSrt(sourceSubPath, -1, tmp))
                return L"자막 파일을 변환하지 못했습니다: " + sourceSubPath;
            cues = ParseSrt(ReadWholeFileUtf8(tmp));
            DeleteFileW(tmp.c_str());
        }
    } else {
        JobProgress(job, 0, L"내장 자막 추출 중…");
        std::wstring tmp = TempSrtPath();
        int ff = track.ffIndex;
        if (!ConvertSubToSrt(mediaPath, ff, tmp)) {
            DeleteFileW(tmp.c_str());
            return L"내장 자막을 추출하지 못했습니다. 텍스트 자막 트랙인지 "
                   L"확인해주세요. (코덱: " +
                   Utf8ToWide(track.codec) + L")";
        }
        cues = ParseSrt(ReadWholeFileUtf8(tmp));
        DeleteFileW(tmp.c_str());
    }
    if (cues.empty())
        return L"자막에서 번역할 텍스트를 찾지 못했습니다.";
    job.cues = cues;
    // Chosen on the UI thread before the job (overwrite ask, v2.0.28).
    job.outputPath = chosenOutputPath.empty()
                         ? DefaultSubtitlePath(mediaPath)
                         : chosenOutputPath;
    return L"";
}
struct SubTranslateResult {
    int state = 3;  // same codes as SubTranslateJob.state
    std::wstring savedPath;
    std::wstring message;
    int fileGen = 0;
};
// Modeless progress window + worker (v2.0.18). Returns immediately;
// the main message loop keeps running, so playback/seek/settings/
// file-open all stay usable. prepare() fills the job on the worker
// thread and returns "" or an error message. Used by the
// selected-track translation and by the whisper-generated-subtitle
// translation (stage 5). Completion is applied in FinishSubTranslateUi.
static bool StartSubTranslateDialog(
    HWND owner, const std::wstring& title,
    const std::function<std::wstring(SubTranslateJob&)>& prepare) {
    if (g_subTranslating) {
        ShowProgressWindow();
        return false;
    }
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);
    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool registered = false;
    if (!registered) {
        registered = true;
        WNDCLASSW wc{};
        wc.lpfnWndProc = SubTranslateProc;
        wc.hInstance = inst;
        wc.lpszClassName = L"EasyPlayerSubTranslate";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = DialogBrush();
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        RegisterClassW(&wc);
    }
    auto ui = std::make_shared<SubTranslateUi>();
    g_subUiPtr = ui;
    g_subUi = ui.get();
    ui->text = L"자막 번역 준비 중… (재생 조작은 그대로 됩니다)";
    ui->job.progress = [ui](int pct, const std::wstring& text) {
        {
            std::lock_guard<std::mutex> lk(ui->mu);
            ui->percent = pct;
            ui->text = text;
        }
        if (ui->dlg) PostMessageW(ui->dlg, WM_APP_SUBTRANSLATE, 0, 0);
    };
    HWND anchor = owner ? owner : g_main;
    const int cw = 500, ch = 200;  // client size at 96 DPI
    int dpi = 96;
    HWND dlg = CreateClientDialog(L"EasyPlayerSubTranslate", title.c_str(),
                                  cw, ch, anchor, inst, &dpi,
                                  WS_MINIMIZEBOX, true);
    auto S = [dpi](int v) { return DpiScale(v, dpi); };
    if (!dlg) {
        g_subUi = nullptr;
        g_subUiPtr.reset();
        SetStatusNote(L"번역 창을 열지 못했습니다.");
        return false;
    }
    ui->dlg = dlg;
    g_progressWnd = dlg;
    ui->font = MakeDpiFont(dpi);
    ui->label = CreateWindowExW(0, L"STATIC", ui->text.c_str(),
                                WS_CHILD | WS_VISIBLE, S(20), S(18),
                                S(cw - 40), S(68), dlg, nullptr, inst,
                                nullptr);
    ui->bar = CreateWindowExW(0, PROGRESS_CLASSW, L"",
                              WS_CHILD | WS_VISIBLE | PBS_SMOOTH, S(20),
                              S(102), S(cw - 40), S(10), dlg, nullptr,
                              inst, nullptr);
    SendMessageW(ui->bar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
    ui->hideBtn = CreateWindowExW(
        0, L"BUTTON", L"숨기기 (계속 진행)",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, S(cw - 294),
        S(ch - 56), S(160), S(34), dlg,
        (HMENU)(intptr_t)ID_PROGRESS_HIDE, inst, nullptr);
    ui->cancelBtn = CreateWindowExW(
        0, L"BUTTON", L"취소",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, S(cw - 124),
        S(ch - 56), S(104), S(34), dlg, (HMENU)(intptr_t)IDCANCEL, inst,
        nullptr);
    if (ui->font) {
        SendMessageW(ui->label, WM_SETFONT, (WPARAM)ui->font, TRUE);
        SendMessageW(ui->hideBtn, WM_SETFONT, (WPARAM)ui->font, TRUE);
        SendMessageW(ui->cancelBtn, WM_SETFONT, (WPARAM)ui->font, TRUE);
    }
    g_subTranslating = true;
    ui->worker = std::thread([ui, prepare]() {
        std::wstring prepErr = prepare(ui->job);
        if (!prepErr.empty()) {
            ui->job.state = 3;
            ui->job.message = prepErr;
        } else if (ui->job.cancel) {
            ui->job.state = 2;
        } else {
            RunSubTranslateJob(ui->job);
        }
        {
            std::lock_guard<std::mutex> lk(ui->mu);
            ui->finished = true;
            if (ui->job.state == 1) ui->percent = 100;
            ui->text = ui->job.message;
        }
        if (ui->dlg) PostMessageW(ui->dlg, WM_APP_SUBTRANSLATE, 0, 0);
    });
    // No activation: keyboard focus stays on the player/settings, so
    // space/arrows keep controlling playback (v2.0.18).
    ShowWindow(dlg, SW_SHOWNOACTIVATE);
    UpdateWindow(dlg);
    return true;
}
// Apply a finished translation on the UI thread. Returns the summary
// shown in the progress window (no modal MessageBox, v2.0.18).
static std::wstring ApplySubTranslateResult(
    const SubTranslateResult& result) {
    std::wstring summary;
    if (result.state == 1) {
        bool sameFile = result.fileGen == g_fileGen;
        if (sameFile) {
            g_set.ccOn = true;
            SaveSettings();
            g_mpv.Cmd({"sub-add", WideToUtf8(result.savedPath), "select"});
            g_externalSubAdded = true;
            RefreshTracks();
            SetStatusNote(L"번역 자막 적용: " + result.savedPath);
            summary = L"번역 자막을 저장하고 적용했습니다.\n" +
                      result.savedPath;
        } else {
            SetStatusNote(L"번역 자막 저장 (파일이 바뀌어 적용은 안 함): " +
                          result.savedPath);
            summary = L"번역 자막을 저장했습니다. 재생 파일이 바뀌어 "
                      L"적용은 하지 않았습니다.\n" +
                      result.savedPath;
        }
    } else if (result.state == 2) {
        SetStatusNote(L"자막 번역을 취소했습니다.");
        summary = L"자막 번역을 취소했습니다.";
    } else {
        summary = result.message.empty() ? L"자막 번역에 실패했습니다."
                                         : result.message;
        SetStatusNote(summary);
    }
    if (g_main) RefreshUi();
    return summary;
}
static void FinishSubTranslateUi(SubTranslateUi& ui) {
    ui.summaryShown = true;
    if (ui.worker.joinable()) ui.worker.join();
    g_subTranslating = false;
    SubTranslateResult result;
    result.state = ui.job.state;
    result.savedPath = ui.job.savedPath;
    result.message = ui.job.message;
    result.fileGen = ui.job.fileGen;
    std::wstring summary = ApplySubTranslateResult(result);
    if (ui.label) SetWindowTextW(ui.label, summary.c_str());
    if (ui.bar && result.state == 1)
        SendMessageW(ui.bar, PBM_SETPOS, 100, 0);
    if (ui.hideBtn) ShowWindow(ui.hideBtn, SW_HIDE);
    if (ui.cancelBtn) {
        SetWindowTextW(ui.cancelBtn, L"닫기");
        EnableWindow(ui.cancelBtn, TRUE);
    }
    // If the window was hidden/minimized, surface the result once.
    if (ui.dlg && !IsWindowVisible(ui.dlg))
        ShowWindow(ui.dlg, SW_SHOWNOACTIVATE);
    MaybeCloseAfterJobs();
}
static void StartSubtitleTranslation(HWND owner) {
    if (g_subTranslating || g_whisperRunning) {
        ShowProgressWindow();
        return;
    }
    RefreshTracks();
    const Track* trackPtr = SelectedSubTrack();
    std::wstring mediaPath;
    { std::lock_guard<std::mutex> lk(g_st.mu); mediaPath = g_st.file; }
    auto tell = [&](const std::wstring& msg) { SetStatusNote(msg); };
    if (mediaPath.empty() || !trackPtr) {
        tell(L"번역할 자막이 선택돼 있지 않습니다. 내장 자막(CC)을 켜고 "
             L"텍스트 자막 트랙을 선택한 뒤 다시 눌러주세요.");
        return;
    }
    Track track = *trackPtr;
    if (IsImageSubCodec(track.codec)) {
        tell(L"이미지 자막(PGS/VobSub)은 텍스트가 없어 번역할 수 없습니다. "
             L"텍스트 자막 트랙을 선택해주세요.");
        return;
    }
    // Default name is <파일이름>.smi (no .ko); ask first when taken.
    std::wstring outputPath;
    if (!ResolveSubtitleSavePath(owner, DefaultSubtitlePath(mediaPath),
                                 outputPath)) {
        tell(L"자막 번역을 취소했습니다 (기존 파일 유지): " +
             DefaultSubtitlePath(mediaPath));
        return;
    }
    StartSubTranslateDialog(
        owner,
        L"자막 " + LangLabelForTarget(g_set.translateLang) + L"로 번역",
        [track, mediaPath, outputPath](SubTranslateJob& job) {
            return PrepareSubTranslateJob(job, track, mediaPath,
                                          outputPath);
        });
}
// Translate a generated subtitle file (.smi/.srt, stage 5) into the saved
// target language and apply it. sourceLang is the detected whisper
// language code ("" = auto-detect in the translator).
static void StartSubtitleTranslationFromFile(HWND owner,
                                             const std::wstring& srtPath,
                                             const std::wstring& mediaPath,
                                             const std::string& sourceLang) {
    if (g_subTranslating || g_whisperRunning) {
        ShowProgressWindow();
        return;
    }
    int fileGen = g_fileGen;
    // Same naming rule: <파일이름>.smi; when the generated file
    // itself has that name, ask overwrite / other name / cancel
    // before translating (never a .ko/.translated suffix).
    std::wstring outputPath;
    if (!ResolveSubtitleSavePath(owner, DefaultSubtitlePath(mediaPath),
                                 outputPath)) {
        SetStatusNote(L"생성 자막 번역을 취소했습니다 (기존 파일 유지): " +
                      DefaultSubtitlePath(mediaPath));
        return;
    }
    StartSubTranslateDialog(
        owner,
        L"생성 자막 " + LangLabelForTarget(g_set.translateLang) + L"로 번역",
        [srtPath, mediaPath, sourceLang, fileGen,
         outputPath](SubTranslateJob& job) {
            job.mediaPath = mediaPath;
            job.target = g_set.translateLang;
            job.sourceSetting = sourceLang.empty() ? "auto" : sourceLang;
            job.fileGen = fileGen;
            JobProgress(job, 0, L"생성 자막 읽는 중…");
            if (FileExtLower(srtPath) == L".srt") {
                job.cues = ParseSrt(ReadWholeFileUtf8(srtPath));
            } else {
                std::wstring tmp = TempSrtPath();
                if (ConvertSubToSrt(srtPath, -1, tmp)) {
                    job.cues = ParseSrt(ReadWholeFileUtf8(tmp));
                    DeleteFileW(tmp.c_str());
                }
            }
            if (job.cues.empty())
                return std::wstring(L"생성 자막에서 번역할 텍스트를 "
                                    L"찾지 못했습니다.");
            job.outputPath = outputPath;
            return std::wstring();
        });
}

static bool HasFileNow();  // fwd (menus section)
// ---------- speech-recognition subtitle generation (stage 5, v2.0.9) ----------
// Chrome live captions cannot be captured as text, so subtitles are
// generated locally with whisper.cpp (MIT, ggml-org): the selected
// audio track is extracted to 16kHz mono WAV with the bundled ffmpeg,
// whisper-cli.exe transcribes it, the result is saved next to the
// media file in the chosen subtitle format (SMI by default, user
// 2026-12-21; <파일이름>.smi, and when that name already exists the
// user is asked overwrite / other name / cancel, v2.0.28) and applied
// immediately. The whisper binaries (whisper-cli.exe + ggml/whisper
// DLLs) ship beside
// EasyPlayer.exe; the model is NOT in the installer and is downloaded
// on first use to %LOCALAPPDATA%\EasyPlayer\models\ with size+SHA-256
// verification. Models (2026-12-21, user asked for more choices):
// tiny/base/small/medium/large-v3-turbo-q5_0/large-v3-turbo, all
// multilingual ggml builds from the official whisper.cpp Hugging
// Face repo (ggerganov/whisper.cpp); sizes and SHA-256 below are the
// repo's LFS values, checked against the HF API on 2026-12-21.
// Default stays small. Measured 2026-12-21 on the
// user PC (6C/12T, 8 threads): small transcribed clean ko/ja/en TTS
// samples essentially perfectly with auto-detect p>0.99 at roughly
// 4-5x realtime; base was also exact on clean speech and ~7x faster
// than small.
// GPU (v2.0.24, user: "GPU 있으면 GPU 써야지"): official CUDA zips are
// 735MB (b5907 win-cuda-12.4) because they bundle cuBLAS, so instead
// whisper.cpp b5907 was built here with GGML_VULKAN=ON (same flags as
// the official CPU zip + Vulkan backend DLL). ggml-vulkan.dll
// (42,151,936B) ships beside the exe; at runtime it only needs the
// GPU driver's vulkan-1.dll (NVIDIA/AMD/Intel), no CUDA runtime.
// ggml loads backends dynamically and whisper falls back to CPU when
// no GPU device is found; -ng forces CPU. Measured on RTX 3090,
// 180s Korean speech, 8 threads: small GPU 4.26s vs CPU 23.65s,
// large-v3-turbo GPU 3.78s vs CPU 82.17s (first GPU run adds ~14s
// shader compile). Subtitle text was identical (small) / complete
// where CPU dropped words (large-v3-turbo).
struct WhisperModelSpec {
    const char* id;           // settings value
    const wchar_t* label;     // settings combo label
    const wchar_t* fileName;  // ggml-*.bin
    long long size;           // exact bytes (Hugging Face LFS)
    const char* sha256;       // lowercase hex
    const wchar_t* url;
    double estFactor;         // recognition seconds per media second
};
static const WhisperModelSpec kWhisperModels[] = {
    {"tiny", L"tiny — 가장 빠름, 정확도 낮음 (78MB)",
     L"ggml-tiny.bin", 77691713LL,
     "be07e048e1e599ad46341c8d2a135645097a538221678b7acdd1b1919c6e1b21",
     L"https://huggingface.co/ggerganov/whisper.cpp/resolve/main/"
     L"ggml-tiny.bin",
     0.03},
    {"base", L"base — 빠름, 정확도는 낮음 (148MB)",
     L"ggml-base.bin", 147951465LL,
     "60ed5bc3dd14eea856493d334349b405782ddcaf0028d4b5df4088345fba2efe",
     L"https://huggingface.co/ggerganov/whisper.cpp/resolve/main/"
     L"ggml-base.bin",
     0.05},
    {"small", L"small — 정확, 한국어/일본어 권장·기본 (488MB)",
     L"ggml-small.bin", 487601967LL,
     "1be3a9b2063867b937e64e2ec7483364a79917e157fa98c5d94b5c1fffea987b",
     L"https://huggingface.co/ggerganov/whisper.cpp/resolve/main/"
     L"ggml-small.bin",
     0.23},
    {"medium", L"medium — 더 정확, 느림 (1.5GB)",
     L"ggml-medium.bin", 1533763059LL,
     "6c14d5adee5f86394037b4e4e8b59f1673b6cee10e3cf0b11bbdbee79c156208",
     L"https://huggingface.co/ggerganov/whisper.cpp/resolve/main/"
     L"ggml-medium.bin",
     0.70},
    {"large-v3-turbo-q5_0",
     L"large-v3-turbo 양자화 — 최고 수준 정확도, 중간 속도 (574MB)",
     L"ggml-large-v3-turbo-q5_0.bin", 574041195LL,
     "394221709cd5ad1f40c46e6031ca61bce88931e6e088c188294c6d5a55ffa7e2",
     L"https://huggingface.co/ggerganov/whisper.cpp/resolve/main/"
     L"ggml-large-v3-turbo-q5_0.bin",
     0.30},
    {"large-v3-turbo",
     L"large-v3-turbo — 최고 정확도, 느리고 큼 (1.6GB)",
     L"ggml-large-v3-turbo.bin", 1624555275LL,
     "1fc70f774d38eb169993ac391eea357ef47c88757ef72ee5943879b7e8e2bc69",
     L"https://huggingface.co/ggerganov/whisper.cpp/resolve/main/"
     L"ggml-large-v3-turbo.bin",
     0.45},
};
static const int kWhisperModelCount =
    (int)(sizeof(kWhisperModels) / sizeof(kWhisperModels[0]));
static const WhisperModelSpec& WhisperModelById(const std::string& id) {
    for (auto& m : kWhisperModels)
        if (id == m.id) return m;
    for (auto& m : kWhisperModels)  // unknown id -> default small
        if (std::string(m.id) == "small") return m;
    return kWhisperModels[0];
}
static std::wstring WhisperModelDir() {
    return AppDataDir() + L"\\models";
}
static std::wstring WhisperModelPath(const WhisperModelSpec& spec) {
    return WhisperModelDir() + L"\\" + spec.fileName;
}
static std::wstring WhisperExePath() {
    return ExeDir() + L"\\whisper-cli.exe";
}
static long long FileSizeOf(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
        return -1;
    return ((long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
}
static bool WhisperModelDownloaded(const WhisperModelSpec& spec) {
    return FileSizeOf(WhisperModelPath(spec)) == spec.size;
}
// One-line size/speed/state summary for the settings tab. Speed is an
// estimate from estFactor (small/base measured on the user PC, the
// rest scaled by model size); state says whether the file is already
// in %LOCALAPPDATA%\EasyPlayer\models or downloads on first use.
static std::wstring WhisperModelInfoText(const WhisperModelSpec& spec) {
    wchar_t speed[64];
    double realtime = spec.estFactor > 0 ? 1.0 / spec.estFactor : 0;
    swprintf(speed, 64, L"예상 속도 약 %.1f배속 (CPU 기준, GPU면 수 배 빠름)", realtime);
    std::wstring size = spec.size >= 1024LL * 1024 * 1024
        ? std::to_wstring(spec.size / (1024 * 1024)) + L"MB"
        : std::to_wstring(spec.size / (1000 * 1000)) + L"MB";
    return std::wstring(spec.label) + L" · " + speed + L" · " +
           (WhisperModelDownloaded(spec)
                ? L"다운로드됨 (바로 사용)"
                : L"아직 없음 — 생성할 때 한 번 내려받음 (진행률 표시, "
                  L"해시 검증)");
}
// Settings value -> whisper -l code. "auto" stays auto; the settings
// combo stores target-style codes, so zh-CN maps to whisper's zh.
static std::string WhisperLangCode(const std::string& setting) {
    static const char* kCodes[] = {"ko", "en", "ja", "zh", "es",
                                   "fr", "de", "it", "pt"};
    std::string base = BaseLangCode(setting);
    for (auto c : kCodes)
        if (base == c) return base;
    return "auto";
}
// whisper-cli -pp line: "whisper_print_progress_callback: progress = 42%"
static bool ParseWhisperProgress(const std::string& line, int& pct) {
    size_t p = line.find("progress =");
    if (p == std::string::npos) return false;
    pct = atoi(line.c_str() + p + 10);
    return pct >= 0 && pct <= 100;
}
// "whisper_full_with_state: auto-detected language: ko (p = 0.994945)"
static bool ParseWhisperDetectedLang(const std::string& line,
                                     std::string& lang) {
    size_t p = line.find("auto-detected language:");
    if (p == std::string::npos) return false;
    p += 23;
    while (p < line.size() && line[p] == ' ') p++;
    size_t e = p;
    while (e < line.size() && line[e] >= 'a' && line[e] <= 'z') e++;
    if (e - p < 2 || e - p > 3) return false;
    lang = line.substr(p, e - p);
    return true;
}
// Segment line "[00:01:23.456 --> 00:01:25.000] text": end seconds.
static bool ParseWhisperSegmentEnd(const std::string& line, double& endSec) {
    if (line.empty() || line[0] != '[') return false;
    size_t arrow = line.find("-->");
    if (arrow == std::string::npos) return false;
    int h = 0, m = 0;
    double sec = 0;
    if (sscanf_s(line.c_str() + arrow + 3, " %d:%d:%lf", &h, &m, &sec) != 3)
        return false;
    endSec = h * 3600 + m * 60 + sec;
    return true;
}
// whisper backend log lines (v2.0.24 GPU): "whisper_backend_init_gpu:
// found GPU device 0: Vulkan0 (type: 1, cnt: 0)", "...: no GPU found",
// "ggml_vulkan: 0 = NVIDIA GeForce RTX 3090 (NVIDIA) | ...".
static bool ParseWhisperGpuDevice(const std::string& line,
                                  std::string& name) {
    size_t p = line.find("ggml_vulkan: 0 = ");
    if (p == std::string::npos) return false;
    p += 17;
    size_t e = line.find(" |", p);
    name = line.substr(p, e == std::string::npos ? std::string::npos
                                                 : e - p);
    return !name.empty();
}
static std::wstring WhisperDeviceLabel(const std::string& setting) {
    if (setting == "gpu") return L"GPU";
    if (setting == "cpu") return L"CPU";
    return L"자동 (GPU 있으면 GPU)";
}
// Silero VAD model (v2.0.25, user report: extraction produced only
// the hallucinated outro line). Without VAD, whisper invents that
// line on silence/music/non-speech: measured 2026-12-21 with
// large-v3-turbo-q5_0 + ja, 60s of silence, low noise and synth
// music each produced it twice (one per 30s window), and the user's
// file produced 340 cues of which 250 were that phrase. With
// --vad the same samples produce zero cues, speech (ko/ja/en, even
// at -25dB) is preserved, and the user's file produced 205 cues
// with zero of that phrase. -nth 0.4 did NOT help. The model
// (885,098B, MIT) ships beside the exe; if it is missing it is
// downloaded once into the models folder with size/SHA-256 checks,
// and if that also fails extraction continues without VAD plus the
// hallucination filter below, with the reason in the log.
static const wchar_t* kVadModelFile = L"ggml-silero-v6.2.0.bin";
static const long long kVadModelSize = 885098;
static const char* kVadModelSha256 =
    "2aa269b785eeb53a82983a20501ddf7c1d9c48e33ab63a41391ac6c9f7fb6987";
static const wchar_t* kVadModelUrl =
    L"https://huggingface.co/ggml-org/whisper-vad/resolve/main/"
    L"ggml-silero-v6.2.0.bin";
// Transcription command. useGpu=false adds -ng (force CPU); with GPU
// allowed, whisper itself falls back to CPU when no GPU is found.
// vadPath empty = no VAD (fallback only).
static std::wstring WhisperTranscribeCommand(
    const std::wstring& modelPath, const std::wstring& wavPath,
    const std::string& lang, const std::wstring& srtBase, int threads,
    bool useGpu, const std::wstring& vadPath = L"") {
    return QuoteArg(WhisperExePath()) + L" -m " + QuoteArg(modelPath) +
           L" -f " + QuoteArg(wavPath) + L" -l " + Utf8ToWide(lang) +
           L" -osrt -of " + QuoteArg(srtBase) + L" -pp -sns -t " +
           std::to_wstring(threads) + (useGpu ? L"" : L" -ng") +
           (vadPath.empty()
                ? std::wstring()
                : L" --vad -vm " + QuoteArg(vadPath));
}
static bool ParseWhisperVadSegments(const std::string& line, int& count) {
    size_t p = line.find("Final speech segments after filtering:");
    if (p == std::string::npos) return false;
    count = atoi(line.c_str() + p + 38);
    return count >= 0;
}
// ---- extracted-audio analysis (log + silence gate) ----
struct WavAnalysis {
    bool ok = false;
    double durationSec = 0;
    double rmsDb = -120;
    double peakDb = -120;
    double silenceRatio = 0;
    double activeRatio = 0;
};
static WavAnalysis AnalyzeWav16k(const std::wstring& path) {
    WavAnalysis a;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return a;
    auto readExact = [&](void* buf, DWORD n) {
        DWORD got = 0;
        return ReadFile(f, buf, n, &got, nullptr) && got == n;
    };
    char riff[12];
    long long dataBytes = -1;
    if (readExact(riff, 12) && memcmp(riff, "RIFF", 4) == 0) {
        for (;;) {
            char hdr[8];
            if (!readExact(hdr, 8)) break;
            unsigned size = (unsigned char)hdr[4] |
                            ((unsigned)(unsigned char)hdr[5] << 8) |
                            ((unsigned)(unsigned char)hdr[6] << 16) |
                            ((unsigned)(unsigned char)hdr[7] << 24);
            if (memcmp(hdr, "data", 4) == 0) { dataBytes = size; break; }
            LARGE_INTEGER skip;
            skip.QuadPart = size + (size & 1);
            if (!SetFilePointerEx(f, skip, nullptr, FILE_CURRENT)) break;
        }
    }
    if (dataBytes < 0) { CloseHandle(f); return a; }
    const int kFrame = 320;
    std::vector<short> buf(65536);
    long long total = 0, frames = 0, silent = 0, active = 0;
    double sumSq = 0;
    int peak = 0;
    double frameSq = 0;
    int frameN = 0;
    long long remaining = dataBytes;
    while (remaining > 0) {
        DWORD want = (DWORD)std::min<long long>(
            remaining, (long long)buf.size() * 2);
        DWORD got = 0;
        if (!ReadFile(f, buf.data(), want, &got, nullptr) || got == 0)
            break;
        remaining -= got;
        int n = (int)(got / 2);
        for (int i = 0; i < n; i++) {
            double v = buf[i] / 32768.0;
            sumSq += v * v;
            frameSq += v * v;
            int av = buf[i] < 0 ? -buf[i] : buf[i];
            if (av > peak) peak = av;
            total++;
            if (++frameN == kFrame) {
                double rms = std::sqrt(frameSq / kFrame);
                double db = rms > 0 ? 20 * std::log10(rms) : -120;
                if (db < -50) silent++;
                if (db > -35) active++;
                frames++;
                frameSq = 0;
                frameN = 0;
            }
        }
    }
    CloseHandle(f);
    if (total == 0) return a;
    a.ok = true;
    a.durationSec = total / 16000.0;
    double rms = std::sqrt(sumSq / total);
    a.rmsDb = rms > 0 ? 20 * std::log10(rms) : -120;
    a.peakDb = peak > 0 ? 20 * std::log10(peak / 32768.0) : -120;
    if (frames > 0) {
        a.silenceRatio = (double)silent / frames;
        a.activeRatio = (double)active / frames;
    }
    return a;
}
// ---- hallucination filter (defense in depth behind VAD) ----
static std::string NormalizeCueText(const std::string& text) {
    std::string out;
    for (unsigned cp : Utf8Codepoints(text)) {
        bool keep = (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') ||
                    (cp >= '0' && cp <= '9') || cp >= 0x80;
        if (!keep) continue;
        if (cp >= 'A' && cp <= 'Z') cp += 32;
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) {
            out += (char)(0xC0 | (cp >> 6));
            out += (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += (char)(0xE0 | (cp >> 12));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        } else {
            out += (char)(0xF0 | (cp >> 18));
            out += (char)(0x80 | ((cp >> 12) & 0x3F));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        }
    }
    return out;
}
static bool IsKnownHallucinationPhrase(const std::string& normalized) {
    static const char* kPhrases[] = {
        "\xE3\x81\x94\xE8\xA6\x96\xE8\x81\xB4\xE3\x81\x82\xE3\x82\x8A\xE3\x81\x8C\xE3\x81\xA8\xE3\x81\x86\xE3\x81\x94\xE3\x81\x96\xE3\x81\x84\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F",
        "\xE3\x81\x94\xE6\xB8\x85\xE8\x81\xB4\xE3\x81\x82\xE3\x82\x8A\xE3\x81\x8C\xE3\x81\xA8\xE3\x81\x86\xE3\x81\x94\xE3\x81\x96\xE3\x81\x84\xE3\x81\xBE\xE3\x81\x97\xE3\x81\x9F",
        "\xE3\x83\x81\xE3\x83\xA3\xE3\x83\xB3\xE3\x83\x8D\xE3\x83\xAB\xE7\x99\xBB\xE9\x8C\xB2\xE3\x82\x88\xE3\x82\x8D\xE3\x81\x97\xE3\x81\x8F\xE3\x81\x8A\xE9\xA1\x98\xE3\x81\x84\xE3\x81\x97\xE3\x81\xBE\xE3\x81\x99",
        "\xEC\x8B\x9C\xEC\xB2\xAD\xED\x95\xB4\xEC\xA3\xBC\xEC\x85\x94\xEC\x84\x9C\xEA\xB0\x90\xEC\x82\xAC\xED\x95\xA9\xEB\x8B\x88\xEB\x8B\xA4",
        "\xEA\xB5\xAC\xEB\x8F\x85\xEA\xB3\xBC\xEC\xA2\x8B\xEC\x95\x84\xEC\x9A\x94\xEB\xB6\x80\xED\x83\x81\xEB\x93\x9C\xEB\xA6\xBD\xEB\x8B\x88\xEB\x8B\xA4",
        "thanksforwatching", "thankyouforwatching",
        "pleasesubscribe", "subscribetomychannel",
    };
    for (auto p : kPhrases)
        if (normalized == p) return true;
    return false;
}
struct CueFilterStats {
    int droppedPhrase = 0;
    int droppedSparse = 0;
    int cappedDuration = 0;
};
// A cue that is ONLY a known outro phrase is dropped when it cannot
// be real speech: >=10s span, repeated, the only cue, or no VAD.
// A single short phrase cue with VAD speech behind it is kept.
// Absurd cue durations (VAD sparse segment, measured up to 1799s)
// are capped to start + clamp(2 + chars*0.3, 3, 15)s when >15s.
static CueFilterStats FilterWhisperCues(std::vector<SubCue>& cues,
                                        bool vadUsed) {
    CueFilterStats st;
    int phraseTotal = 0;
    for (auto& c : cues)
        if (IsKnownHallucinationPhrase(NormalizeCueText(c.text)))
            phraseTotal++;
    std::vector<SubCue> kept;
    for (auto& c : cues) {
        long long startMs = 0, endMs = 0;
        if (!ParseSrtTimingMs(c.timing, startMs, endMs) ||
            endMs <= startMs) {
            kept.push_back(c);
            continue;
        }
        double dur = (endMs - startMs) / 1000.0;
        int chars = (int)Utf8Codepoints(c.text).size();
        bool phrase = IsKnownHallucinationPhrase(NormalizeCueText(c.text));
        if (phrase && (dur >= 10 || phraseTotal >= 2 ||
                       cues.size() == 1 || !vadUsed)) {
            st.droppedPhrase++;
            continue;
        }
        if (!vadUsed && dur >= 25 && chars < dur * 1.5) {
            st.droppedSparse++;
            continue;
        }
        double cap = std::clamp(2.0 + chars * 0.3, 3.0, 15.0);
        if (dur > 15 && dur > cap) {
            long long newEnd = startMs + (long long)(cap * 1000);
            auto fmt = [](long long ms) {
                char b[32];
                snprintf(b, sizeof b, "%02lld:%02lld:%02lld,%03lld",
                         ms / 3600000, (ms / 60000) % 60, (ms / 1000) % 60,
                         ms % 1000);
                return std::string(b);
            };
            c.timing = fmt(startMs) + " --> " + fmt(newEnd);
            st.cappedDuration++;
        }
        kept.push_back(c);
    }
    cues = kept;
    return st;
}
// <파일이름>.<ext> next to the media (v2.0.28 naming rule; no
// .whisper avoidance suffix). The GUI resolves collisions with
// ResolveSubtitleSavePath before the run starts.
static std::wstring WhisperOutputPath(const std::wstring& mediaPath,
                                      const std::string& format = "") {
    return DefaultSubtitlePath(mediaPath, format);
}
static bool Sha256FileHex(const std::wstring& path, std::string& hexOut,
                          const std::atomic<bool>* cancel = nullptr) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    bool ok = CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_AES,
                                   CRYPT_VERIFYCONTEXT) &&
              CryptCreateHash(prov, CALG_SHA_256, 0, 0, &hash);
    char buf[262144];
    DWORD got = 0;
    while (ok && ReadFile(f, buf, sizeof buf, &got, nullptr) && got > 0) {
        if (cancel && *cancel) { ok = false; break; }
        ok = CryptHashData(hash, (const BYTE*)buf, got, 0) != FALSE;
    }
    CloseHandle(f);
    BYTE digest[32];
    DWORD digestLen = sizeof digest;
    if (ok)
        ok = CryptGetHashParam(hash, HP_HASHVAL, digest, &digestLen, 0) &&
             digestLen == 32;
    if (hash) CryptDestroyHash(hash);
    if (prov) CryptReleaseContext(prov, 0);
    if (!ok) return false;
    static const char* kHex = "0123456789abcdef";
    hexOut.clear();
    for (int i = 0; i < 32; i++) {
        hexOut += kHex[digest[i] >> 4];
        hexOut += kHex[digest[i] & 15];
    }
    return true;
}
// Download url -> destPath (a .part file the caller renames after
// verification) with WinHTTP. Follows redirects (Hugging Face resolve
// -> CDN). progress(downloaded, total) is called at most every 200ms;
// total is expectedSize when the server does not send a length.
static bool DownloadFileWinHttp(
    const std::wstring& url, const std::wstring& destPath,
    long long expectedSize,
    const std::function<void(long long, long long)>& progress,
    const std::atomic<bool>& cancel, std::wstring& err) {
    // Minimal URL split: scheme://host[:port]/path
    size_t schemeEnd = url.find(L"://");
    if (schemeEnd == std::wstring::npos) {
        err = L"잘못된 다운로드 주소입니다.";
        return false;
    }
    bool https = url.compare(0, schemeEnd, L"https") == 0;
    std::wstring rest = url.substr(schemeEnd + 3);
    size_t slash = rest.find(L'/');
    std::wstring hostPort =
        slash == std::wstring::npos ? rest : rest.substr(0, slash);
    std::wstring path =
        slash == std::wstring::npos ? L"/" : rest.substr(slash);
    std::wstring host = hostPort;
    int port = https ? 443 : 80;
    size_t colon = hostPort.rfind(L':');
    if (colon != std::wstring::npos) {
        host = hostPort.substr(0, colon);
        port = _wtoi(hostPort.substr(colon + 1).c_str());
    }
    HINTERNET session = WinHttpOpen(L"EasyPlayer/2.0.9",
                                    WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        err = L"네트워크를 초기화하지 못했습니다.";
        return false;
    }
    WinHttpSetTimeouts(session, 30000, 30000, 30000, 60000);
    HINTERNET connect = WinHttpConnect(session, host.c_str(),
                                       (INTERNET_PORT)port, 0);
    HINTERNET request = nullptr;
    if (connect)
        request = WinHttpOpenRequest(
            connect, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            https ? WINHTTP_FLAG_SECURE : 0);
    bool ok = false;
    HANDLE file = INVALID_HANDLE_VALUE;
    if (request) {
        DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY,
                         &redirect, sizeof redirect);
        if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                               WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(request, nullptr)) {
            DWORD status = 0, statusLen = sizeof status;
            WinHttpQueryHeaders(request,
                                WINHTTP_QUERY_STATUS_CODE |
                                    WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status,
                                &statusLen, WINHTTP_NO_HEADER_INDEX);
            if (status != 200) {
                err = L"다운로드 서버가 오류를 반환했습니다 (HTTP " +
                      std::to_wstring(status) + L").";
            } else {
                long long total = expectedSize;
                wchar_t lenBuf[64] = {};
                DWORD lenBufLen = sizeof lenBuf;
                if (WinHttpQueryHeaders(
                        request, WINHTTP_QUERY_CONTENT_LENGTH,
                        WINHTTP_HEADER_NAME_BY_INDEX, lenBuf, &lenBufLen,
                        WINHTTP_NO_HEADER_INDEX)) {
                    long long serverLen = _wtoi64(lenBuf);
                    if (serverLen > 0) total = serverLen;
                }
                file = CreateFileW(destPath.c_str(), GENERIC_WRITE, 0,
                                   nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file == INVALID_HANDLE_VALUE) {
                    err = L"모델 파일을 만들지 못했습니다: " + destPath;
                } else {
                    ok = true;
                    long long downloaded = 0;
                    long long lastReport = 0;
                    char buf[131072];
                    for (;;) {
                        if (cancel) { ok = false; break; }
                        DWORD avail = 0;
                        if (!WinHttpQueryDataAvailable(request, &avail)) {
                            err = L"다운로드 중 연결이 끊겼습니다.";
                            ok = false;
                            break;
                        }
                        if (avail == 0) break;
                        DWORD want =
                            std::min<DWORD>(avail, (DWORD)sizeof buf);
                        DWORD got = 0;
                        if (!WinHttpReadData(request, buf, want, &got) ||
                            got == 0) {
                            err = L"다운로드 중 연결이 끊겼습니다.";
                            ok = false;
                            break;
                        }
                        DWORD written = 0;
                        if (!WriteFile(file, buf, got, &written, nullptr) ||
                            written != got) {
                            err = L"모델 파일을 쓰지 못했습니다 (디스크 "
                                  L"공간을 확인해주세요).";
                            ok = false;
                            break;
                        }
                        downloaded += got;
                        long long now = NowMs();
                        if (progress && now - lastReport >= 200) {
                            lastReport = now;
                            progress(downloaded, total);
                        }
                    }
                    if (ok && progress) progress(downloaded, total);
                }
            }
        } else {
            err = L"다운로드 서버에 연결하지 못했습니다. 인터넷 연결을 "
                  L"확인해주세요.";
        }
    } else {
        err = L"다운로드 서버에 연결하지 못했습니다. 인터넷 연결을 "
              L"확인해주세요.";
    }
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    if (!ok) DeleteFileW(destPath.c_str());
    return ok;
}
// Run a hidden process, merging stdout+stderr into line callbacks.
// Returns the exit code, -1 when cancelled (process terminated), or
// -2 when the process could not be started. tail keeps the last
// output for error messages.
static int RunCaptureProcess(
    const std::wstring& cmd, const std::atomic<bool>& cancel,
    const std::function<void(const std::string&)>& onLine,
    std::string* tail = nullptr) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -2;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = nul;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    // Below-normal priority: extraction/transcription must not starve
    // playback or UI input (whisper alone uses up to 8 threads).
    BOOL started = CreateProcessW(
        nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr,
        &si, &pi);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
        CloseHandle(rd);
        return -2;
    }
    std::thread reader([&]() {
        std::string pending;
        char buf[8192];
        DWORD got = 0;
        while (ReadFile(rd, buf, sizeof buf, &got, nullptr) && got > 0) {
            pending.append(buf, got);
            size_t pos;
            while ((pos = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, pos);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                pending.erase(0, pos + 1);
                if (tail) {
                    *tail += line + "\n";
                    if (tail->size() > 8192)
                        tail->erase(0, tail->size() - 8192);
                }
                if (onLine) onLine(line);
            }
        }
        if (!pending.empty()) {
            if (tail) *tail += pending;
            if (onLine) onLine(pending);
        }
    });
    bool cancelled = false;
    for (;;) {
        DWORD wait = WaitForSingleObject(pi.hProcess, 100);
        if (wait == WAIT_OBJECT_0) break;
        if (cancel) {
            cancelled = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
    }
    reader.join();
    CloseHandle(rd);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return cancelled ? -1 : (int)code;
}

struct WhisperJob {
    // input
    std::wstring mediaPath;
    int audioFfIndex = -1;      // ffmpeg stream index; -1 = first audio
    double durationSec = 0;     // for progress/estimate; 0 = unknown
    std::string modelId = "small";
    std::string langSetting = "auto";
    std::string deviceSetting = "auto";  // auto/gpu/cpu (snapshot)
    std::string subFormat = "smi";  // snapshot of g_set.subFileFormat
    std::wstring outputOverride;  // CLI only; empty = naming rule
    int fileGen = 0;
    std::atomic<bool> cancel{false};
    std::function<void(int, const std::wstring&)> progress;
    // Situation log lines for the progress dialog log area (and CLI).
    std::function<void(const std::wstring&)> log;
    // output
    int state = 0;  // 0 running, 1 done, 2 cancelled, 3 error
    std::wstring message;
    std::wstring savedPath;
    std::string detectedLang;
    std::wstring usedDevice;  // actual device, for log/summary
    int cueCount = 0;
    bool modelDownloaded = false;
};
static void WhisperProgress(WhisperJob& job, int pct,
                            const std::wstring& text) {
    if (job.progress) job.progress(std::clamp(pct, 0, 100), text);
}
static void WhisperLog(WhisperJob& job, const std::wstring& text) {
    if (job.log) job.log(text);
}
static std::wstring WhisperTempDir() {
    wchar_t dir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, dir);
    std::wstring out = std::wstring(dir) + L"EasyPlayer";
    SHCreateDirectoryExW(nullptr, out.c_str(), nullptr);
    return out;
}
// Make sure the model file is present and intact; download it (with
// progress in the 0..100 phase range) when missing or size-mismatched.
static bool EnsureWhisperModel(
    WhisperJob& job, const WhisperModelSpec& spec, std::wstring& modelPath,
    const std::function<void(int, const std::wstring&)>& phaseProgress) {
    modelPath = WhisperModelPath(spec);
    if (FileSizeOf(modelPath) == spec.size) {
        WhisperLog(job, L"모델 준비됨: " + Utf8ToWide(spec.id) + L" (" +
                            modelPath + L")");
        return true;
    }
    SHCreateDirectoryExW(nullptr, WhisperModelDir().c_str(), nullptr);
    if (FileExists(modelPath)) DeleteFileW(modelPath.c_str());
    std::wstring part = modelPath + L".part";
    DeleteFileW(part.c_str());
    std::wstring sizeMb = std::to_wstring(spec.size / (1024 * 1024));
    phaseProgress(0, L"음성인식 모델(" + Utf8ToWide(spec.id) + L", " +
                         sizeMb + L"MB)을 처음 한 번 내려받습니다…");
    WhisperLog(job, L"모델 다운로드 시작: " + Utf8ToWide(spec.id) +
                        L" (" + sizeMb + L"MB) → " + modelPath);
    int lastLogPct = -10;
    std::wstring err;
    bool ok = DownloadFileWinHttp(
        spec.url, part, spec.size,
        [&](long long downloaded, long long total) {
            int pct = total > 0 ? (int)(downloaded * 100 / total) : 0;
            phaseProgress(pct,
                          L"음성인식 모델(" + Utf8ToWide(spec.id) +
                              L") 다운로드 중… " + std::to_wstring(pct) +
                              L"% (" +
                              std::to_wstring(downloaded / (1024 * 1024)) +
                              L"MB / " + sizeMb + L"MB)");
            if (pct >= lastLogPct + 10) {
                lastLogPct = pct;
                WhisperLog(job, L"모델 다운로드 " +
                                    std::to_wstring(pct) + L"% (" +
                                    std::to_wstring(downloaded /
                                                     (1024 * 1024)) +
                                    L"MB / " + sizeMb + L"MB)");
            }
        },
        job.cancel, err);
    if (!ok) {
        DeleteFileW(part.c_str());
        if (job.cancel) {
            job.state = 2;
        } else {
            job.state = 3;
            job.message = L"음성인식 모델을 내려받지 못했습니다. " + err +
                          L" 다시 시도하면 다운로드를 새로 시작합니다.";
        }
        WhisperLog(job, job.cancel ? L"모델 다운로드 취소됨"
                                   : L"오류: " + job.message);
        return false;
    }
    job.modelDownloaded = true;
    WhisperLog(job, L"모델 다운로드 완료, 크기/SHA-256 확인 중…");
    phaseProgress(100, L"모델 파일 확인 중…");
    std::string sha;
    if (FileSizeOf(part) != spec.size ||
        !Sha256FileHex(part, sha, &job.cancel) || sha != spec.sha256) {
        DeleteFileW(part.c_str());
        if (job.cancel) {
            job.state = 2;
        } else {
            job.state = 3;
            job.message = L"내려받은 모델 파일이 손상됐습니다 (크기/해시 "
                          L"불일치). 다시 시도해주세요.";
        }
        return false;
    }
    if (!MoveFileExW(part.c_str(), modelPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(part.c_str());
        job.state = 3;
        job.message = L"모델 파일을 저장하지 못했습니다: " + modelPath;
        return false;
    }
    return true;
}
// ffmpeg command that extracts the SELECTED audio track of the media
// FILE from the very beginning to the end as 16kHz mono WAV.
// Deliberately NO -ss/-t: extraction is independent of the current
// playback position/state and of the sound currently playing
// (2026-12-21 user report). Selftest asserts there is no -ss.
static std::wstring WhisperExtractCommand(const std::wstring& mediaPath,
                                          int audioFfIndex,
                                          const std::wstring& wavPath) {
    std::wstring mapArg = audioFfIndex >= 0
                              ? L"0:" + std::to_wstring(audioFfIndex)
                              : std::wstring(L"0:a:0");
    return QuoteArg(FfmpegPath()) +
           L" -hide_banner -nostdin -y -i " + QuoteArg(mediaPath) +
           L" -map " + mapArg + L" -vn -ac 1 -ar 16000 -c:a pcm_s16le " +
           QuoteArg(wavPath);
}
// Display label for the whisper speech language setting. Default is
// auto-recognition; this is separate from Chrome live caption's
// "말하는 언어" (captionLang).
static std::wstring WhisperLangLabel(const std::string& setting) {
    std::string code = WhisperLangCode(setting);
    if (code == "auto") return L"자동인식 (기본값)";
    return LangLabelForTarget(code == "zh" ? "zh-CN" : code);
}
// Locate the Silero VAD model: beside the exe (shipped), else the
// models folder (downloaded once, size/SHA-256 verified). Returns
// "" when unavailable; extraction then runs without VAD and the
// log says why (hallucination filter still applies).
static std::wstring EnsureVadModel(WhisperJob& job) {
    auto valid = [](const std::wstring& path) {
        if (FileSizeOf(path) != kVadModelSize) return false;
        std::string sha;
        return Sha256FileHex(path, sha) && sha == kVadModelSha256;
    };
    std::wstring beside = ExeDir() + L"\\" + kVadModelFile;
    if (valid(beside)) return beside;
    std::wstring inModels = WhisperModelDir() + L"\\" + kVadModelFile;
    if (valid(inModels)) return inModels;
    SHCreateDirectoryExW(nullptr, WhisperModelDir().c_str(), nullptr);
    std::wstring part = inModels + L".part";
    DeleteFileW(part.c_str());
    WhisperLog(job, L"음성 구간 검출(VAD) 모델을 처음 한 번 내려받습니다 "
                    L"(0.9MB)…");
    std::wstring err;
    bool ok = DownloadFileWinHttp(kVadModelUrl, part, kVadModelSize,
                                  nullptr, job.cancel, err);
    if (ok && valid(part) &&
        MoveFileExW(part.c_str(), inModels.c_str(),
                    MOVEFILE_REPLACE_EXISTING)) {
        WhisperLog(job, L"VAD 모델 준비됨: " + inModels);
        return inModels;
    }
    DeleteFileW(part.c_str());
    WhisperLog(job, L"VAD 모델을 준비하지 못해 음성 구간 검출 없이 "
                    L"진행합니다" +
                        (err.empty() ? std::wstring()
                                     : L" (" + err + L")") +
                        L". 무음/음악 구간 환각 문구는 필터로 제거합니다.");
    return L"";
}
// Full pipeline: model -> 16kHz WAV extract -> whisper-cli -> subtitle.
// Runs on a worker thread; progress percent is overall (model download
// 0..40 when needed, extraction next, recognition to 100).
static bool RunWhisperJob(WhisperJob& job) {
    const WhisperModelSpec& spec = WhisperModelById(job.modelId);
    std::wstring modelPath = WhisperModelPath(spec);
    bool needDownload = FileSizeOf(modelPath) != spec.size;
    int extractFrom = needDownload ? 40 : 0;
    int recogFrom = needDownload ? 45 : 5;
    auto phase = [&](int from, int to) {
        return [&job, from, to](int pct, const std::wstring& text) {
            WhisperProgress(job, from + (to - from) * pct / 100, text);
        };
    };
    WhisperLog(job, L"파일: " + job.mediaPath);
    WhisperLog(job, L"모델: " + Utf8ToWide(spec.id) + L" · 음성 언어: " +
                        WhisperLangLabel(job.langSetting) +
                        (job.durationSec > 0
                             ? L" · 길이 " +
                                   Utf8ToWide(FmtTime(job.durationSec))
                             : std::wstring()));
    if (!FileExists(WhisperExePath())) {
        job.state = 3;
        job.message = L"음성인식 엔진(whisper-cli.exe)을 찾을 수 없습니다. "
                      L"EasyPlayer를 다시 설치해주세요.";
        WhisperLog(job, L"오류: " + job.message);
        return false;
    }
    if (!EnsureWhisperModel(job, spec, modelPath, phase(0, extractFrom)))
        return false;
    if (job.cancel) { job.state = 2; return false; }

    std::wstring tempDir = WhisperTempDir();
    std::wstring tag = L"whisper-" +
                       std::to_wstring(GetCurrentProcessId()) + L"-" +
                       std::to_wstring(NowMs() % 1000000);
    std::wstring wavPath = tempDir + L"\\" + tag + L".wav";
    std::wstring srtBase = tempDir + L"\\" + tag;
    std::wstring srtPath = srtBase + L".srt";
    auto cleanup = [&]() {
        DeleteFileW(wavPath.c_str());
        DeleteFileW(srtPath.c_str());
    };

    // 1) Extract the selected audio track of the FILE, from the start
    // to the end, as 16kHz mono WAV (never the currently playing
    // sound / playback position).
    WhisperLog(job, L"오디오 추출 시작: 파일 처음부터 끝까지, " +
                        (job.audioFfIndex >= 0
                             ? L"선택 트랙(stream " +
                                   std::to_wstring(job.audioFfIndex) + L")"
                             : std::wstring(L"첫 오디오 트랙")) +
                        L" → 16kHz 모노 WAV");
    WhisperProgress(job, extractFrom,
                    L"파일 처음부터 끝까지 음성 추출 중… (재생 위치와 "
                    L"무관합니다)");
    std::wstring ffCmd =
        WhisperExtractCommand(job.mediaPath, job.audioFfIndex, wavPath);
    std::string ffTail;
    int ffCode = RunCaptureProcess(
        ffCmd, job.cancel,
        [&](const std::string& line) {
            // ffmpeg stats: "... time=00:01:23.45 ..."
            size_t p = line.find("time=");
            if (p == std::string::npos || job.durationSec <= 0) return;
            int h = 0, m = 0;
            double sec = 0;
            if (sscanf_s(line.c_str() + p + 5, "%d:%d:%lf", &h, &m, &sec) ==
                3) {
                double done = h * 3600 + m * 60 + sec;
                int pct = (int)(done * 100 / job.durationSec);
                phase(extractFrom, recogFrom)(
                    std::clamp(pct, 0, 100),
                    L"파일 처음부터 끝까지 음성 추출 중… " +
                        std::to_wstring(std::clamp(pct, 0, 100)) +
                        L"% (재생 위치와 무관합니다)");
            }
        },
        &ffTail);
    if (ffCode == -1 || job.cancel) {
        cleanup();
        job.state = 2;
        WhisperLog(job, L"오디오 추출 취소됨");
        return false;
    }
    if (ffCode != 0 || FileSizeOf(wavPath) <= 44) {
        cleanup();
        job.state = 3;
        job.message = L"영상에서 음성을 추출하지 못했습니다. 오디오 트랙이 "
                      L"있는 파일인지 확인해주세요.";
        WhisperLog(job, L"오류: " + job.message + L" (ffmpeg 종료 코드 " +
                            std::to_wstring(ffCode) + L")");
        return false;
    }
    WhisperLog(job, L"오디오 추출 완료: " +
                        Utf8ToWide(FmtTime(
                            (double)FileSizeOf(wavPath) / 32000.0)) +
                        L" 분량 (" +
                        std::to_wstring(FileSizeOf(wavPath) /
                                         (1024 * 1024)) +
                        L"MB)");
    // Audio facts for the log (length/volume/silence/track/language
    // are all shown so a wrong or silent track is diagnosable), and
    // a hard gate: a (near-)silent track must not become a
    // hallucinated subtitle file.
    WavAnalysis analysis = AnalyzeWav16k(wavPath);
    if (analysis.ok) {
        wchar_t ab[256];
        swprintf(ab, 256,
                 L"오디오 분석: 길이 %s, 평균 음량 %.1fdB, 최대 %.1fdB, "
                 L"무음 구간 %.0f%%, 소리 있는 구간 %.0f%%",
                 Utf8ToWide(FmtTime(analysis.durationSec)).c_str(),
                 analysis.rmsDb, analysis.peakDb,
                 analysis.silenceRatio * 100, analysis.activeRatio * 100);
        WhisperLog(job, ab);
        if (analysis.peakDb < -50) {
            cleanup();
            job.state = 3;
            job.message =
                L"선택한 오디오 트랙이 거의 무음이라 자막을 만들 수 "
                L"없습니다. 다른 오디오 트랙을 골라 다시 변환해주세요.";
            WhisperLog(job, L"오류: " + job.message);
            return false;
        }
    }
    std::wstring vadPath = EnsureVadModel(job);
    bool vadUsed = !vadPath.empty();
    if (job.cancel) { cleanup(); job.state = 2; return false; }
    WhisperLog(job, vadUsed
                        ? L"음성 구간 검출(VAD) 켜짐: 대사 구간만 "
                          L"인식합니다 (무음/음악 환각 방지)"
                        : L"음성 구간 검출(VAD) 꺼짐: 전체 구간을 "
                          L"인식합니다");

    // 2) Transcribe. Progress from -pp callbacks and segment end times
    // (whichever is further), detected language from the log line.
    // Device: auto/gpu lets whisper use the Vulkan GPU backend when a
    // GPU is present (it falls back to CPU itself when none is found);
    // cpu forces -ng. If a GPU attempt fails outright, retry once on
    // CPU so extraction still completes (v2.0.24).
    std::string lang = WhisperLangCode(job.langSetting);
    job.detectedLang = lang == "auto" ? "" : lang;
    SYSTEM_INFO sysInfo{};
    GetSystemInfo(&sysInfo);
    int threads = std::clamp((int)sysInfo.dwNumberOfProcessors - 2, 2, 8);
    bool wantGpu = job.deviceSetting != "cpu";
    WhisperProgress(job, recogFrom,
                    L"파일 처음부터 음성인식 시작… (모델 " +
                        Utf8ToWide(spec.id) + L", 음성 언어 " +
                        WhisperLangLabel(job.langSetting) + L", 장치 " +
                        WhisperDeviceLabel(job.deviceSetting) +
                        L", 긴 파일은 오래 걸릴 수 있습니다)");
    long long recogStart = NowMs();
    int segCount = 0;
    int vadSegments = -1;
    std::string tail;
    int code = 1;
    for (int attempt = 0; attempt < 2; attempt++) {
        bool useGpu = wantGpu && attempt == 0;
        if (attempt > 0) {
            DeleteFileW(srtPath.c_str());
            WhisperLog(job, L"GPU 전사에 실패해 CPU로 다시 시도합니다.");
        }
        std::wstring cmd = WhisperTranscribeCommand(
            modelPath, wavPath, lang, srtBase, threads, useGpu, vadPath);
        WhisperLog(job, L"전사 시작: whisper " + Utf8ToWide(spec.id) +
                            L", 언어 " + WhisperLangLabel(job.langSetting) +
                            L", 장치 설정 " +
                            WhisperDeviceLabel(job.deviceSetting) +
                            (useGpu ? L" (GPU 사용 시도)"
                                    : L" (CPU " +
                                          std::to_wstring(threads) +
                                          L"스레드)"));
        int bestPct = 0;
        segCount = 0;
        int lastSegLogPct = -10;
        bool detectedLogged = false;
        bool deviceLogged = false;
        std::string gpuName;
        tail.clear();
        code = RunCaptureProcess(
            cmd, job.cancel,
            [&](const std::string& line) {
                std::string name;
                if (ParseWhisperGpuDevice(line, name) && gpuName.empty())
                    gpuName = name;
                if (!deviceLogged &&
                    line.find("found GPU device") != std::string::npos) {
                    deviceLogged = true;
                    job.usedDevice =
                        L"GPU" + (gpuName.empty()
                                      ? std::wstring()
                                      : L" (" + Utf8ToWide(gpuName) + L")");
                    WhisperLog(job, L"사용 장치: " + job.usedDevice +
                                        L" (Vulkan)");
                } else if (!deviceLogged &&
                           line.find("no GPU found") !=
                               std::string::npos) {
                    deviceLogged = true;
                    job.usedDevice = L"CPU";
                    WhisperLog(job,
                               useGpu ? L"사용 장치: CPU (GPU를 찾지 못해 "
                                        L"자동 폴백, " +
                                            std::to_wstring(threads) +
                                            L"스레드)"
                                      : L"사용 장치: CPU (" +
                                            std::to_wstring(threads) +
                                            L"스레드)");
                }
                int vadN = -1;
                if (ParseWhisperVadSegments(line, vadN)) {
                    vadSegments = vadN;
                    WhisperLog(job, L"VAD 음성 구간: " +
                                        std::to_wstring(vadN) + L"개");
                }
                std::string detected;
                if (ParseWhisperDetectedLang(line, detected)) {
                    job.detectedLang = detected;
                    if (!detectedLogged) {
                        detectedLogged = true;
                        WhisperLog(job, L"언어 자동인식 결과: " +
                                            LangLabelForTarget(
                                                detected == "zh" ? "zh-CN"
                                                                 : detected) +
                                            L" (" + Utf8ToWide(detected) +
                                            L")");
                    }
                }
                int pct = -1;
                if (ParseWhisperProgress(line, pct))
                    bestPct = std::max(bestPct, pct);
                double endSec = 0;
                bool isSegment = ParseWhisperSegmentEnd(line, endSec);
                if (isSegment) {
                    segCount++;
                    if (job.durationSec > 0)
                        bestPct = std::max(
                            bestPct, (int)(endSec * 100 / job.durationSec));
                    int segPct = job.durationSec > 0
                                     ? (int)(endSec * 100 / job.durationSec)
                                     : segCount;
                    if (segPct >= lastSegLogPct + 10 || segCount == 1) {
                        lastSegLogPct = segPct;
                        WhisperLog(job,
                                   L"전사 진행: 영상 " +
                                       Utf8ToWide(FmtTime(endSec)) +
                                       (job.durationSec > 0
                                            ? L" / " +
                                                  Utf8ToWide(FmtTime(
                                                      job.durationSec)) +
                                                  L" (" +
                                                  std::to_wstring(
                                                      std::clamp(segPct, 0,
                                                                 100)) +
                                                  L"%)"
                                            : std::wstring()) +
                                       L", 자막 " +
                                       std::to_wstring(segCount) +
                                       L"줄 생성됨");
                    }
                }
                if (pct >= 0 || endSec > 0) {
                    long long elapsed = (NowMs() - recogStart) / 1000;
                    std::wstring text = L"파일 처음부터 음성인식 중… " +
                                        std::to_wstring(bestPct) + L"%";
                    if (endSec > 0)
                        text += L" (영상 " +
                                Utf8ToWide(FmtTime(endSec)) + L" 지점)";
                    text += L", 경과 " + Utf8ToWide(FmtTime((double)elapsed));
                    phase(recogFrom, 100)(std::clamp(bestPct, 0, 100), text);
                }
            },
            &tail);
        if (code == -1 || job.cancel) break;
        if (code == 0 && FileExists(srtPath)) break;
        if (!useGpu) break;  // CPU attempt failed: no further fallback
    }
    if (code == -1 || job.cancel) {
        cleanup();
        job.state = 2;
        WhisperLog(job, L"전사 취소됨 (자막 " +
                            std::to_wstring(segCount) + L"줄까지 생성)");
        return false;
    }
    if (code != 0 || !FileExists(srtPath)) {
        cleanup();
        job.state = 3;
        job.message = L"음성인식에 실패했습니다 (whisper 종료 코드 " +
                      std::to_wstring(code) + L").";
        WhisperLog(job, L"오류: " + job.message);
        return false;
    }
    WhisperLog(job, L"전사 완료: 자막 " + std::to_wstring(segCount) +
                        L"줄" +
                        (vadSegments >= 0
                             ? L", VAD 음성 구간 " +
                                   std::to_wstring(vadSegments) + L"개"
                             : std::wstring()) +
                        L", 사용 장치 " +
                        (job.usedDevice.empty() ? std::wstring(L"CPU")
                                                : job.usedDevice) +
                        L", 경과 " +
                        Utf8ToWide(FmtTime(
                            (double)(NowMs() - recogStart) / 1000.0)));

    // 3) Save next to the media file (BOM added for other players).
    std::string content = ReadWholeFileUtf8(srtPath);
    auto cues = ParseSrt(content);
    int rawCues = (int)cues.size();
    CueFilterStats filter = FilterWhisperCues(cues, vadUsed);
    if (filter.droppedPhrase || filter.droppedSparse ||
        filter.cappedDuration) {
        WhisperLog(job, L"환각/이상 구간 정리: 상투 문구 " +
                            std::to_wstring(filter.droppedPhrase) +
                            L"줄 제거, 긴 무대사 구간 " +
                            std::to_wstring(filter.droppedSparse) +
                            L"줄 제거, 너무 긴 자막 시간 " +
                            std::to_wstring(filter.cappedDuration) +
                            L"줄 조정 (원본 " +
                            std::to_wstring(rawCues) + L"줄 → " +
                            std::to_wstring(cues.size()) + L"줄)");
    }
    if (cues.empty()) {
        cleanup();
        job.state = 3;
        job.message =
            vadUsed && vadSegments == 0
                ? L"음성 구간을 찾지 못했습니다. 대사가 없는 "
                  L"파일이거나 선택한 오디오 트랙에 대사가 없을 수 "
                  L"있습니다. 변환 창에서 다른 파일/트랙으로 다시 "
                  L"진행해보세요."
                : L"음성을 인식하지 못했습니다. 대사가 없는 파일이거나 "
                  L"소리가 너무 작을 수 있습니다.";
        WhisperLog(job, L"오류: " + job.message);
        return false;
    }
    job.cueCount = (int)cues.size();
    std::wstring outPath = job.outputOverride.empty()
                               ? WhisperOutputPath(job.mediaPath,
                                                   job.subFormat)
                               : job.outputOverride;
    std::vector<std::string> texts;
    for (auto& c : cues) texts.push_back(c.text);
    auto writeOut = [&](const std::wstring& path) {
        // Both formats are written from the filtered cues.
        if (FileExtLower(path) == L".smi")
            return WriteSmiFile(path, cues, texts,
                                job.detectedLang.empty()
                                    ? "ko"
                                    : job.detectedLang);
        // SRT from the filtered cues too (renumbered), so removed
        // hallucination lines never reach the file.
        return WriteSrtFile(path, cues, texts);
    };
    bool fellBack = false;
    if (!writeOut(outPath)) {
        // Media folder not writable (e.g. read-only drive): keep the
        // subtitle under AppData instead of losing the work.
        std::wstring dir = AppDataDir() + L"\\generated";
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        outPath = dir + L"\\" + StemName(job.mediaPath) +
                  SubFormatExt(job.subFormat);
        fellBack = true;
        if (!writeOut(outPath)) {
            cleanup();
            job.state = 3;
            job.message = L"생성 자막을 저장하지 못했습니다: " + outPath;
            return false;
        }
    }
    cleanup();
    job.savedPath = outPath;
    job.state = 1;
    WhisperLog(job, L"자막 저장 완료: " + outPath + L" (" +
                        std::to_wstring(job.cueCount) + L"줄" +
                        (job.detectedLang.empty()
                             ? std::wstring()
                             : L", 인식 언어 " +
                                   Utf8ToWide(job.detectedLang)) +
                        L")");
    job.message = fellBack
                      ? L"영상 폴더에 쓸 수 없어 다른 곳에 저장했습니다."
                      : L"";
    WhisperProgress(job, 100, L"음성인식 자막 생성 완료");
    return true;
}

// ---- GUI: progress dialog + start from menu/settings ----
// The dialog shows a situation log (단계별 기록) that scrolls and can
// be copied, and extraction can run on the playing file or on files
// picked separately (queue, in order). Playback stays controllable.
std::atomic<bool> g_whisperRunning{false};
struct WhisperResult {
    std::wstring mediaPath;
    std::wstring savedPath;
    std::wstring message;
    std::string detectedLang;
    int cueCount = 0;
    int state = 0;  // 1 done, 2 cancelled, 3 error
};
struct WhisperUi {
    HWND dlg = nullptr;
    HWND label = nullptr;
    HWND bar = nullptr;
    HWND logEdit = nullptr;
    HWND hideBtn = nullptr;
    HWND cancelBtn = nullptr;
    HWND translateBtn = nullptr;
    // Rerun controls (v2.0.25): file picker + option combos, usable
    // whenever no run is in progress.
    HWND fileEdit = nullptr;
    HWND pickBtn = nullptr;
    HWND playingBtn = nullptr;
    HWND startBtn = nullptr;
    HWND modelCombo = nullptr;
    HWND langCombo = nullptr;
    HWND deviceCombo = nullptr;
    HWND formatCombo = nullptr;
    HWND autoTrCheck = nullptr;
    HWND clearLogCheck = nullptr;
    int runCount = 0;
    HFONT font = nullptr;
    std::thread worker;
    std::mutex mu;
    int percent = 0;
    std::wstring text;
    std::vector<std::wstring> pendingLog;
    bool finished = false;
    bool summaryShown = false;
    long long startMs = 0;
    std::atomic<bool> cancelAll{false};
    std::shared_ptr<WhisperJob> currentJob;  // guarded by mu
    std::vector<WhisperResult> results;
    std::vector<std::wstring> files;
    // Single-file translation offer after a successful extraction.
    std::wstring offerSavedPath, offerMediaPath;
    std::string offerLang;
};
static WhisperUi* g_whisperUi = nullptr;
static std::shared_ptr<WhisperUi> g_whisperUiPtr;
static void FinishWhisperUi(WhisperUi& ui);  // fwd
static void CancelWhisperUi(WhisperUi& ui) {
    ui.cancelAll = true;
    std::shared_ptr<WhisperJob> job;
    {
        std::lock_guard<std::mutex> lk(ui.mu);
        job = ui.currentJob;
    }
    if (job) job->cancel = true;
}
static double ProbeDurationSec(const std::wstring& mediaPath);  // fwd
static const Track* SelectedAudioTrack() {
    for (auto& t : g_tracks)
        if (t.type == "audio" && t.selected) return &t;
    return nullptr;
}
// Single extraction entry label (v2.0.26, user: "현재파일 추출,
// 선택해서 추출이 필요없이 추출창에서 시작만 있으면 되는데. 현재
// 재생중인 영상이 선택된 상태이기만 하면되지나, 옵션 조종 후 이후에
// 하면 되고"): menus/settings have ONE "영상 자막 추출…" item that
// opens the extraction window with the playing file preselected;
// options and the start button live in that window. The item is
// always enabled (the window opens even with no file playing, in
// file-pick state); while a job runs it reopens the progress window.
static void WhisperMenuState(std::wstring& label, bool& enabled) {
    label = g_whisperRunning
                ? L"영상 자막 추출 (생성 중… 진행 창 열기)"
                : L"영상 자막 추출…";
    enabled = true;
}
static void WhisperUiLog(WhisperUi& ui, const std::wstring& line) {
    long long elapsed = ui.startMs > 0 ? (NowMs() - ui.startMs) / 1000 : 0;
    std::wstring stamped = L"[" + Utf8ToWide(FmtTime((double)elapsed)) +
                           L"] " + line;
    {
        std::lock_guard<std::mutex> lk(ui.mu);
        ui.pendingLog.push_back(stamped);
    }
    if (ui.dlg) PostMessageW(ui.dlg, WM_APP_WHISPER, 0, 0);
}
static void LaunchWhisperRun(std::shared_ptr<WhisperUi> ui);  // fwd
// Show the currently selected file(s) in the conversion window.
static void WhisperUiRefreshFiles(WhisperUi& ui) {
    if (!ui.fileEdit) return;
    std::wstring text;
    if (ui.files.empty()) {
        text = L"(파일 없음 — 파일 선택을 눌러주세요)";
    } else if (ui.files.size() == 1) {
        text = ui.files[0];
    } else {
        text = ui.files[0] + L" 외 " +
               std::to_wstring(ui.files.size() - 1) + L"개";
    }
    SetWindowTextW(ui.fileEdit, text.c_str());
}
// Option/file controls are editable only between runs; during a run
// only 취소/숨기기 work (options snapshot is already taken).
static void WhisperUiSetControlsEnabled(WhisperUi& ui, bool running) {
    HWND ctls[] = {ui.pickBtn, ui.playingBtn, ui.modelCombo,
                   ui.langCombo, ui.deviceCombo, ui.formatCombo,
                   ui.autoTrCheck, ui.clearLogCheck};
    for (HWND c : ctls)
        if (c) EnableWindow(c, running ? FALSE : TRUE);
    if (ui.startBtn) {
        EnableWindow(ui.startBtn,
                     (!running && !ui.files.empty()) ? TRUE : FALSE);
        SetWindowTextW(ui.startBtn,
                       ui.runCount > 0 ? L"다시 추출" : L"추출 시작");
    }
}
// Fill option combos from saved settings (model override wins).
static void WhisperUiSyncControls(WhisperUi& ui,
                                  const std::string& modelOverride) {
    if (ui.modelCombo) {
        std::string want = modelOverride.empty() ? g_set.whisperModel
                                                 : modelOverride;
        for (int i = 0; i < kWhisperModelCount; i++)
            if (want == kWhisperModels[i].id)
                SendMessageW(ui.modelCombo, CB_SETCURSEL, i, 0);
    }
    if (ui.langCombo) {
        int sel = 0;  // 자동인식 (기본값)
        if (g_set.whisperLang != "auto") {
            for (int i = 0; i < kLangCount; i++)
                if (WhisperLangCode(g_set.whisperLang) ==
                    WhisperLangCode(kLangOptions[i].targetCode))
                    sel = i + 1;
        }
        SendMessageW(ui.langCombo, CB_SETCURSEL, sel, 0);
    }
    if (ui.deviceCombo)
        SendMessageW(ui.deviceCombo, CB_SETCURSEL,
                     g_set.whisperDevice == "gpu" ? 1
                     : g_set.whisperDevice == "cpu" ? 2 : 0, 0);
    if (ui.formatCombo)
        SendMessageW(ui.formatCombo, CB_SETCURSEL,
                     g_set.subFileFormat == "srt" ? 1 : 0, 0);
    if (ui.autoTrCheck)
        SendMessageW(ui.autoTrCheck, BM_SETCHECK,
                     g_set.whisperAutoTranslate ? BST_CHECKED
                                                : BST_UNCHECKED, 0);
}
// Idle state before the first run (v2.0.26): the window opens with
// the playing file preselected (or empty for file-pick), options
// editable, and nothing runs until 추출 시작 is pressed.
// summaryShown=true makes X/닫기 close the window (nothing to hide).
static void WhisperUiShowIdle(WhisperUi& ui) {
    ui.summaryShown = true;
    ui.finished = false;
    ui.percent = 0;
    if (ui.bar) SendMessageW(ui.bar, PBM_SETPOS, 0, 0);
    if (ui.translateBtn) ShowWindow(ui.translateBtn, SW_HIDE);
    if (ui.hideBtn) ShowWindow(ui.hideBtn, SW_HIDE);
    if (ui.cancelBtn) {
        SetWindowTextW(ui.cancelBtn, L"닫기");
        EnableWindow(ui.cancelBtn, TRUE);
    }
    if (ui.label)
        SetWindowTextW(
            ui.label,
            ui.files.empty()
                ? L"파일 바꾸기로 영상/음성 파일을 고르고 옵션을 확인한 "
                  L"뒤 '추출 시작'을 누르세요.\n파일 처음부터 끝까지 "
                  L"음성을 추출해 자막을 만듭니다 (재생 위치와 무관)."
                : L"선택된 파일을 파일 처음부터 끝까지 추출합니다. "
                  L"옵션을 확인하고 '추출 시작'을 누르세요.\n재생/"
                  L"일시정지/탐색을 해도 추출에는 영향이 없습니다.");
    WhisperUiSetControlsEnabled(ui, false);
}
// Read the window options back into saved settings (so the menu and
// settings tab agree with what the window last ran).
static void WhisperUiReadControls(WhisperUi& ui) {
    if (ui.modelCombo) {
        int sel = (int)SendMessageW(ui.modelCombo, CB_GETCURSEL, 0, 0);
        if (sel >= 0 && sel < kWhisperModelCount)
            g_set.whisperModel = kWhisperModels[sel].id;
    }
    if (ui.langCombo) {
        int sel = (int)SendMessageW(ui.langCombo, CB_GETCURSEL, 0, 0);
        g_set.whisperLang =
            sel <= 0 ? "auto" : kLangOptions[sel - 1].targetCode;
    }
    if (ui.deviceCombo) {
        int sel = (int)SendMessageW(ui.deviceCombo, CB_GETCURSEL, 0, 0);
        g_set.whisperDevice = sel == 1 ? "gpu" : sel == 2 ? "cpu" : "auto";
    }
    if (ui.formatCombo) {
        int sel = (int)SendMessageW(ui.formatCombo, CB_GETCURSEL, 0, 0);
        g_set.subFileFormat = sel == 1 ? "srt" : "smi";
    }
    if (ui.autoTrCheck)
        g_set.whisperAutoTranslate =
            SendMessageW(ui.autoTrCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
    SaveSettings();
}
static LRESULT CALLBACK WhisperProc(HWND hwnd, UINT msg, WPARAM wp,
                                    LPARAM lp) {
    WhisperUi* ui = g_whisperUi;
    switch (msg) {
    EP_DLG_CTLCOLOR_CASES
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (!ui) return 0;
        if (id == ID_WHISPER_PICK && !g_whisperRunning) {
            auto picked = OpenFilesDialog(false, true);
            std::vector<std::wstring> media;
            for (auto& f : picked) {
                std::wstring ext = FileExtLower(f);
                if (ext == L".m3u8" || ext == L".m3u" ||
                    IsSubtitleFile(f))
                    continue;
                if (std::find(media.begin(), media.end(), f) ==
                    media.end())
                    media.push_back(f);
            }
            if (!media.empty()) {
                ui->files = media;
                WhisperUiRefreshFiles(*ui);
                WhisperUiSetControlsEnabled(*ui, false);
                WhisperUiLog(*ui, L"파일 선택: " +
                                      std::to_wstring(media.size()) +
                                      L"개 — " + media[0] +
                                      (media.size() > 1
                                           ? L" 외 " +
                                                 std::to_wstring(
                                                     media.size() - 1) +
                                                 L"개"
                                           : std::wstring()));
            }
        } else if (id == ID_WHISPER_PLAYING && !g_whisperRunning) {
            std::wstring playing;
            {
                std::lock_guard<std::mutex> lk(g_st.mu);
                if (g_st.hasFile) playing = g_st.file;
            }
            if (!playing.empty()) {
                ui->files = {playing};
                WhisperUiRefreshFiles(*ui);
                WhisperUiSetControlsEnabled(*ui, false);
                WhisperUiLog(*ui, L"현재 재생 파일 선택: " + playing);
            } else if (ui->label) {
                SetWindowTextW(ui->label,
                               L"재생 중인 파일이 없습니다. 파일 바꾸기로 "
                               L"골라주세요.");
            }
        } else if (id == ID_WHISPER_START && !g_whisperRunning &&
                   !g_subTranslating && !ui->files.empty()) {
            WhisperUiReadControls(*ui);
            if (g_whisperUiPtr) LaunchWhisperRun(g_whisperUiPtr);
        } else if (id == ID_PROGRESS_HIDE) {
            ShowWindow(hwnd, SW_HIDE);
            SetStatusNote(L"자막 추출은 계속 진행 중입니다. 자막 메뉴의 "
                          L"'영상 자막 추출…'으로 볼 수 있습니다.");
        } else if (id == ID_PROGRESS_TRANSLATE) {
            std::wstring saved = ui->offerSavedPath;
            std::wstring media = ui->offerMediaPath;
            std::string lang = ui->offerLang;
            DestroyWindow(hwnd);
            StartSubtitleTranslationFromFile(g_main, saved, media, lang);
        } else if (id == IDCANCEL) {
            if (ui->summaryShown) {
                DestroyWindow(hwnd);
            } else {
                CancelWhisperUi(*ui);
                if (ui->label)
                    SetWindowTextW(ui->label,
                                   L"취소 중… (대기열 전체를 멈춥니다)");
                EnableWindow(GetDlgItem(hwnd, IDCANCEL), FALSE);
            }
        }
        return 0;
    }
    case WM_CLOSE:
        // X hides, it does not cancel (v2.0.18). 취소 is the cancel.
        if (ui && !ui->summaryShown) {
            ShowWindow(hwnd, SW_HIDE);
            SetStatusNote(L"자막 추출은 계속 진행 중입니다. 자막 메뉴의 "
                          L"'영상 자막 추출…'으로 볼 수 있습니다.");
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_TIMER:
    case WM_APP_WHISPER: {
        if (!ui) return 0;
        int pct;
        std::wstring text;
        bool finished;
        std::vector<std::wstring> lines;
        {
            std::lock_guard<std::mutex> lk(ui->mu);
            pct = ui->percent;
            text = ui->text;
            finished = ui->finished;
            lines.swap(ui->pendingLog);
        }
        if (ui->bar) SendMessageW(ui->bar, PBM_SETPOS, pct, 0);
        if (ui->label && !text.empty() && !ui->summaryShown) {
            if (!finished && ui->startMs > 0) {
                long long elapsed = (NowMs() - ui->startMs) / 1000;
                text += L"\n전체 경과 " +
                        Utf8ToWide(FmtTime((double)elapsed)) +
                        L" · 파일 처음부터 추출 중이라 재생을 멈추거나 "
                        L"위치를 옮겨도 영향이 없습니다.";
            }
            SetWindowTextW(ui->label, text.c_str());
        }
        if (ui->logEdit && !lines.empty()) {
            for (auto& line : lines) {
                int len = GetWindowTextLengthW(ui->logEdit);
                SendMessageW(ui->logEdit, EM_SETSEL, len, len);
                std::wstring add = line + L"\r\n";
                SendMessageW(ui->logEdit, EM_REPLACESEL, FALSE,
                             (LPARAM)add.c_str());
            }
            // Auto-scroll to the newest line.
            SendMessageW(ui->logEdit, EM_SCROLLCARET, 0, 0);
        }
        if (finished && !ui->summaryShown) FinishWhisperUi(*ui);
        return 0;
    }
    case WM_DESTROY:
        KillTimer(hwnd, 1);
        if (g_progressWnd == hwnd) g_progressWnd = nullptr;
        if (ui) {
            if (ui->font) DeleteObject(ui->font);
            ui->dlg = nullptr;
        }
        g_whisperUi = nullptr;
        g_whisperUiPtr.reset();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
// Queue runner + conversion window (v2.0.25 rerun controls): files
// are transcribed in order, each from its own beginning; the result
// subtitle is saved next to each file (.smi by default) and applied
// at once when it is the playing file. The window itself can pick
// other files and change model/language/device/format/translate
// options, then run again without closing (user request
// 2026-12-21: "변환창에서 다른 파일과 옵션을 선택해서 다시
// 진행할수있도록 해줘"). Modeless throughout (v2.0.18 rules).
static void LaunchWhisperRun(std::shared_ptr<WhisperUi> ui) {
    if (!ui || g_whisperRunning || ui->files.empty()) return;
    if (ui->worker.joinable()) ui->worker.join();
    // Snapshot of the playing file (track choice + apply-at-once).
    std::wstring playingPath;
    int playingAudioFfIndex = -1;
    double playingDuration = 0;
    {
        std::lock_guard<std::mutex> lk(g_st.mu);
        if (g_st.hasFile) playingPath = g_st.file;
    }
    if (!playingPath.empty()) {
        RefreshTracks();
        const Track* audio = SelectedAudioTrack();
        playingAudioFfIndex = audio ? audio->ffIndex : -1;
        playingDuration = g_mpv.GetDouble("duration", 0);
    }
    std::vector<std::wstring> files = ui->files;
    std::string modelId = g_set.whisperModel;
    std::string langSetting = g_set.whisperLang;
    std::string deviceSetting = g_set.whisperDevice;
    std::string subFormat = g_set.subFileFormat;
    // Save-name rule (v2.0.28): <파일이름>.smi next to each file, no
    // suffix. Resolve every output on the UI thread before the long
    // run: an existing name asks overwrite / other name / skip this
    // file (also when two queued files would save to the same name).
    std::vector<std::wstring> outputs;
    {
        std::vector<std::wstring> keptFiles;
        for (auto& f : files) {
            std::wstring def = WhisperOutputPath(f, subFormat);
            bool planned = false;
            for (auto& o : outputs)
                if (_wcsicmp(o.c_str(), def.c_str()) == 0) planned = true;
            std::wstring chosen;
            if (!ResolveSubtitleSavePath(ui->dlg, def, chosen, planned)) {
                WhisperUiLog(*ui, L"건너뜀 (기존 파일 유지): " + def);
                continue;
            }
            keptFiles.push_back(f);
            outputs.push_back(chosen);
        }
        files = keptFiles;
        if (files.empty()) {
            SetStatusNote(L"자막 추출을 취소했습니다 (기존 파일 유지)");
            return;
        }
    }
    const WhisperModelSpec& spec = WhisperModelById(modelId);
    bool needDownload = FileSizeOf(WhisperModelPath(spec)) != spec.size;
    // Reset per-run state; the window and its log survive reruns.
    ui->cancelAll = false;
    ui->finished = false;
    ui->summaryShown = false;
    ui->results.clear();
    ui->offerSavedPath.clear();
    ui->offerMediaPath.clear();
    ui->offerLang.clear();
    ui->percent = 0;
    ui->startMs = NowMs();
    ui->runCount++;
    ui->text = L"파일 처음부터 끝까지 음성을 추출해 자막을 만듭니다. "
               L"지금 재생 중인 위치·소리와는 무관하고, 재생/일시정지/"
               L"탐색/파일 교체/설정을 해도 추출은 그대로 진행됩니다.\n"
               L"음성 언어: " +
               WhisperLangLabel(langSetting) + L" · 장치: " +
               WhisperDeviceLabel(deviceSetting) + L" · 모델: " +
               Utf8ToWide(spec.id) + L" · 형식: " +
               (subFormat == "srt" ? L"SRT" : L"SMI") + L" · 파일 " +
               std::to_wstring(files.size()) + L"개";
    if (needDownload)
        ui->text += L"\n처음 한 번 모델(" +
                    std::to_wstring(spec.size / (1024 * 1024)) +
                    L"MB)을 내려받습니다.";
    if (ui->label) SetWindowTextW(ui->label, ui->text.c_str());
    if (ui->bar) SendMessageW(ui->bar, PBM_SETPOS, 0, 0);
    if (ui->translateBtn) ShowWindow(ui->translateBtn, SW_HIDE);
    if (ui->hideBtn) ShowWindow(ui->hideBtn, SW_SHOW);
    if (ui->cancelBtn) {
        SetWindowTextW(ui->cancelBtn, L"취소");
        EnableWindow(ui->cancelBtn, TRUE);
    }
    bool clearLog = ui->clearLogCheck &&
                    SendMessageW(ui->clearLogCheck, BM_GETCHECK, 0, 0) ==
                        BST_CHECKED;
    if (clearLog && ui->logEdit) SetWindowTextW(ui->logEdit, L"");
    WhisperUiSetControlsEnabled(*ui, true);
    g_whisperRunning = true;
    WhisperUiLog(*ui, L"──── 변환 " + std::to_wstring(ui->runCount) +
                          L"회차 ──── 파일 " +
                          std::to_wstring(files.size()) + L"개, 모델 " +
                          Utf8ToWide(spec.id) + L", 음성 언어 " +
                          WhisperLangLabel(langSetting) + L", 장치 " +
                          WhisperDeviceLabel(deviceSetting) + L", 형식 " +
                          (subFormat == "srt" ? L"SRT" : L"SMI") +
                          (g_set.whisperAutoTranslate
                               ? L", 번역까지"
                               : L""));
    for (size_t i = 0; i < files.size(); i++)
        WhisperUiLog(*ui, L"대기 " + std::to_wstring(i + 1) + L"/" +
                              std::to_wstring(files.size()) + L": " +
                              files[i]);
    ui->worker = std::thread([ui, files, outputs, modelId, langSetting, deviceSetting, subFormat,
                              playingPath, playingAudioFfIndex,
                              playingDuration]() {
        auto samePath = [](const std::wstring& a, const std::wstring& b) {
            return !a.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
        };
        int total = (int)files.size();
        for (int i = 0; i < total; i++) {
            if (ui->cancelAll) {
                WhisperUiLog(*ui, L"대기열 취소: 남은 파일 " +
                                      std::to_wstring(total - i) +
                                      L"개는 변환하지 않습니다.");
                break;
            }
            auto job = std::make_shared<WhisperJob>();
            job->mediaPath = files[i];
            job->modelId = modelId;
            job->langSetting = langSetting;
            job->deviceSetting = deviceSetting;
            job->subFormat = subFormat;
            job->outputOverride = outputs[i];
            bool isPlaying = samePath(files[i], playingPath);
            job->audioFfIndex = isPlaying ? playingAudioFfIndex : -1;
            job->durationSec = isPlaying ? playingDuration
                                         : ProbeDurationSec(files[i]);
            std::wstring prefix = L"[" + std::to_wstring(i + 1) + L"/" +
                                  std::to_wstring(total) + L"] " +
                                  BaseName(files[i]) + L"\n";
            job->progress = [ui, i, total, prefix](
                                int pct, const std::wstring& text) {
                {
                    std::lock_guard<std::mutex> lk(ui->mu);
                    ui->percent =
                        (i * 100 + std::clamp(pct, 0, 100)) / total;
                    ui->text = prefix + text +
                               (total > 1
                                    ? L"\n남은 파일 " +
                                          std::to_wstring(total - i - 1) +
                                          L"개 (취소하면 대기열 전체 중단)"
                                    : std::wstring());
                }
                if (ui->dlg) PostMessageW(ui->dlg, WM_APP_WHISPER, 0, 0);
            };
            job->log = [ui, i, total](const std::wstring& line) {
                WhisperUiLog(*ui, (total > 1 ? L"(" +
                                                   std::to_wstring(i + 1) +
                                                   L"/" +
                                                   std::to_wstring(total) +
                                                   L") "
                                             : std::wstring()) +
                                      line);
            };
            {
                std::lock_guard<std::mutex> lk(ui->mu);
                ui->currentJob = job;
            }
            WhisperUiLog(*ui, L"변환 시작 (" + std::to_wstring(i + 1) +
                                  L"/" + std::to_wstring(total) +
                                  L"): " + files[i]);
            RunWhisperJob(*job);
            {
                std::lock_guard<std::mutex> lk(ui->mu);
                ui->currentJob.reset();
            }
            WhisperResult r;
            r.mediaPath = job->mediaPath;
            r.savedPath = job->savedPath;
            r.message = job->message;
            r.detectedLang = job->detectedLang;
            r.cueCount = job->cueCount;
            r.state = job->state;
            ui->results.push_back(r);
            if (job->state == 2) {
                WhisperUiLog(*ui, L"취소됨: " + BaseName(files[i]));
                break;
            }
            if (job->state != 1)
                WhisperUiLog(*ui, L"실패: " + BaseName(files[i]) +
                                      (job->message.empty()
                                           ? std::wstring()
                                           : L" — " + job->message));
        }
        {
            std::lock_guard<std::mutex> lk(ui->mu);
            ui->finished = true;
            if (!ui->cancelAll) ui->percent = 100;
        }
        if (ui->dlg) PostMessageW(ui->dlg, WM_APP_WHISPER, 0, 0);
    });
    if (ui->dlg) {
        ShowWindow(ui->dlg, SW_SHOWNOACTIVATE);
        UpdateWindow(ui->dlg);
    }
    SetStatusNote(L"자막 추출 시작 (백그라운드) — 재생 조작은 그대로 "
                  L"됩니다");
}
static void StartWhisperForFiles(HWND owner,
                                 const std::vector<std::wstring>& files,
                                 const std::string& modelOverride = "",
                                 bool autoStart = true) {
    HWND anchor = owner ? owner : g_main;
    if (autoStart && files.empty()) return;
    if (g_whisperRunning || g_subTranslating) {
        ShowProgressWindow();
        SetStatusNote(g_whisperRunning
                          ? L"음성인식 자막을 이미 생성 중입니다."
                          : L"자막 번역이 진행 중입니다.");
        return;
    }
    if (!modelOverride.empty() && modelOverride != g_set.whisperModel) {
        g_set.whisperModel = modelOverride;
        SaveSettings();
    }
    // Reuse the existing conversion window between runs (v2.0.25).
    if (g_whisperUiPtr && g_whisperUi && g_whisperUi->dlg &&
        IsWindow(g_whisperUi->dlg)) {
        g_whisperUi->files = files;
        WhisperUiRefreshFiles(*g_whisperUi);
        WhisperUiSyncControls(*g_whisperUi, modelOverride);
        g_progressWnd = g_whisperUi->dlg;
        if (autoStart) {
            LaunchWhisperRun(g_whisperUiPtr);
        } else {
            WhisperUiShowIdle(*g_whisperUi);
            ShowModelessWindow(g_whisperUi->dlg);
        }
        return;
    }
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);
    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool registered = false;
    if (!registered) {
        registered = true;
        WNDCLASSW wc{};
        wc.lpfnWndProc = WhisperProc;
        wc.hInstance = inst;
        wc.lpszClassName = L"EasyPlayerWhisper";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = DialogBrush();
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        RegisterClassW(&wc);
    }
    auto ui = std::make_shared<WhisperUi>();
    g_whisperUiPtr = ui;
    g_whisperUi = ui.get();
    ui->files = files;
    const int cw = 680, ch = 660;  // client size at 96 DPI
    int dpi = 96;
    HWND dlg = CreateClientDialog(L"EasyPlayerWhisper",
                                  L"영상 자막 추출 (음성인식)", cw, ch,
                                  anchor, inst, &dpi, WS_MINIMIZEBOX, true);
    auto S = [dpi](int v) { return DpiScale(v, dpi); };
    if (!dlg) {
        g_whisperUi = nullptr;
        g_whisperUiPtr.reset();
        SetStatusNote(L"생성 창을 열지 못했습니다.");
        return;
    }
    ui->dlg = dlg;
    g_progressWnd = dlg;
    ui->font = MakeDpiFont(dpi);
    std::vector<HWND> fontCtls;
    auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style,
                  int x, int y, int w, int h, int id = 0,
                  DWORD exStyle = 0) {
        HWND c = CreateWindowExW(
            exStyle, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y),
            S(w), S(h), dlg, (HMENU)(intptr_t)id, inst, nullptr);
        fontCtls.push_back(c);
        return c;
    };
    ui->label = mk(L"STATIC", L"", 0, 20, 16, cw - 40, 58);
    // File row: current selection + pick / playing-file buttons.
    ui->fileEdit = mk(L"EDIT", L"", ES_READONLY | ES_AUTOHSCROLL, 20, 82,
                      340, 32, 0, WS_EX_CLIENTEDGE);
    ui->pickBtn = mk(L"BUTTON", L"파일 바꾸기…",
                     WS_TABSTOP | BS_PUSHBUTTON, 368, 82, 124, 32,
                     ID_WHISPER_PICK);
    ui->playingBtn = mk(L"BUTTON", L"현재 재생 파일",
                        WS_TABSTOP | BS_PUSHBUTTON, 500, 82, 160, 32,
                        ID_WHISPER_PLAYING);
    // Option rows: model / language / device / format / toggles.
    mk(L"STATIC", L"모델:", 0, 20, 124, 42, 20);
    ui->modelCombo = mk(L"COMBOBOX", L"",
                        WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 66, 118,
                        296, 220, ID_WHISPER_MODEL);
    for (int i = 0; i < kWhisperModelCount; i++) {
        std::wstring label = kWhisperModels[i].label;
        if (WhisperModelDownloaded(kWhisperModels[i]))
            label += L" (다운로드됨)";
        SendMessageW(ui->modelCombo, CB_ADDSTRING, 0,
                     (LPARAM)label.c_str());
    }
    mk(L"STATIC", L"언어:", 0, 378, 124, 42, 20);
    ui->langCombo = mk(L"COMBOBOX", L"",
                       WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 424, 118,
                       236, 220, ID_WHISPER_LANG);
    SendMessageW(ui->langCombo, CB_ADDSTRING, 0,
                 (LPARAM)L"자동인식 (기본값)");
    for (int i = 0; i < kLangCount; i++)
        SendMessageW(ui->langCombo, CB_ADDSTRING, 0,
                     (LPARAM)kLangOptions[i].label);
    mk(L"STATIC", L"장치:", 0, 20, 160, 42, 20);
    ui->deviceCombo = mk(L"COMBOBOX", L"",
                         WS_TABSTOP | CBS_DROPDOWNLIST, 66, 154, 140, 160,
                         ID_WHISPER_DEVICE);
    for (auto t : {L"자동 (GPU 있으면 GPU)", L"GPU", L"CPU만"})
        SendMessageW(ui->deviceCombo, CB_ADDSTRING, 0, (LPARAM)t);
    mk(L"STATIC", L"형식:", 0, 222, 160, 42, 20);
    ui->formatCombo = mk(L"COMBOBOX", L"",
                         WS_TABSTOP | CBS_DROPDOWNLIST, 268, 154, 100, 120,
                         ID_WHISPER_FORMAT);
    SendMessageW(ui->formatCombo, CB_ADDSTRING, 0, (LPARAM)L"SMI (기본)");
    SendMessageW(ui->formatCombo, CB_ADDSTRING, 0, (LPARAM)L"SRT");
    ui->autoTrCheck = mk(L"BUTTON", L"번역까지 하기",
                         WS_TABSTOP | BS_AUTOCHECKBOX, 384, 156, 132, 26,
                         ID_WHISPER_AUTOTR);
    ui->clearLogCheck = mk(L"BUTTON", L"재실행 시 로그 지우기",
                           WS_TABSTOP | BS_AUTOCHECKBOX, 520, 156, 140, 26,
                           ID_WHISPER_CLEARLOG);
    ui->bar = mk(PROGRESS_CLASSW, L"", PBS_SMOOTH, 20, 196, cw - 40, 10);
    SendMessageW(ui->bar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
    mk(L"STATIC", L"변환 상황 로그 (복사 가능):", 0, 20, 220, cw - 40, 20);
    ui->logEdit = mk(L"EDIT", L"",
                     WS_VSCROLL | ES_MULTILINE | ES_READONLY |
                         ES_AUTOVSCROLL,
                     20, 244, cw - 40, ch - 244 - 72, 0, WS_EX_CLIENTEDGE);
    ui->translateBtn = mk(L"BUTTON", L"한국어로 번역",
                          WS_TABSTOP | BS_PUSHBUTTON, 20, ch - 56, 160, 34,
                          ID_PROGRESS_TRANSLATE);
    ShowWindow(ui->translateBtn, SW_HIDE);
    ui->hideBtn = mk(L"BUTTON", L"숨기기 (계속 진행)",
                     WS_TABSTOP | BS_PUSHBUTTON, cw - 454, ch - 56, 160, 34,
                     ID_PROGRESS_HIDE);
    ui->startBtn = mk(L"BUTTON", L"추출 시작",
                      WS_TABSTOP | BS_DEFPUSHBUTTON, cw - 284, ch - 56, 160,
                      34, ID_WHISPER_START);
    ui->cancelBtn = mk(L"BUTTON", L"취소", WS_TABSTOP | BS_PUSHBUTTON,
                       cw - 114, ch - 56, 94, 34, IDCANCEL);
    if (ui->font)
        for (HWND c : fontCtls)
            if (c) SendMessageW(c, WM_SETFONT, (WPARAM)ui->font, TRUE);
    SetTimer(dlg, 1, 1000, nullptr);
    WhisperUiRefreshFiles(*ui);
    WhisperUiSyncControls(*ui, modelOverride);
    if (autoStart) {
        LaunchWhisperRun(ui);
    } else {
        // Opened from the single menu/settings entry (v2.0.26):
        // preselected file + options, run only on 추출 시작.
        WhisperUiShowIdle(*ui);
        ShowModelessWindow(dlg);
    }
}
// Completion on the UI thread: apply the subtitle if it belongs to
// the file playing NOW (the user may have switched files meanwhile),
// report in the progress window itself, offer translation as a
// button. No modal MessageBox (v2.0.18).
static void FinishWhisperUi(WhisperUi& ui) {
    ui.summaryShown = true;
    if (ui.worker.joinable()) ui.worker.join();
    g_whisperRunning = false;
    auto samePath = [](const std::wstring& a, const std::wstring& b) {
        return !a.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
    };
    int done = 0, failed = 0;
    bool cancelled = ui.cancelAll;
    const WhisperResult* applied = nullptr;
    const WhisperResult* firstDone = nullptr;
    std::wstring nowPlaying;
    {
        std::lock_guard<std::mutex> lk(g_st.mu);
        if (g_st.hasFile) nowPlaying = g_st.file;
    }
    std::wstring detail;
    for (auto& r : ui.results) {
        if (r.state == 1) {
            done++;
            detail += L"\n완료: " + r.savedPath + L" (자막 " +
                      std::to_wstring(r.cueCount) + L"줄" +
                      (r.detectedLang.empty()
                           ? std::wstring()
                           : L", 인식 언어 " +
                                 LangLabelForTarget(
                                     r.detectedLang == "zh"
                                         ? "zh-CN"
                                         : r.detectedLang)) +
                      L")";
            if (!firstDone) firstDone = &r;
            if (samePath(r.mediaPath, nowPlaying)) applied = &r;
        } else if (r.state == 2) {
            cancelled = true;
        } else {
            failed++;
            detail += L"\n실패: " + BaseName(r.mediaPath) +
                      (r.message.empty() ? std::wstring()
                                         : L" — " + r.message);
        }
    }
    if (applied) {
        g_set.ccOn = true;
        SaveSettings();
        g_mpv.Cmd({"sub-add", WideToUtf8(applied->savedPath), "select"});
        g_externalSubAdded = true;
        RefreshTracks();
        SetStatusNote(L"음성인식 자막 적용: " + applied->savedPath);
    } else if (done > 0) {
        SetStatusNote(L"음성인식 자막 저장 완료 (" +
                      std::to_wstring(done) + L"개)");
    } else if (cancelled) {
        SetStatusNote(L"음성인식 자막 생성을 취소했습니다.");
    }
    if (g_main) RefreshUi();
    std::wstring summary =
        L"영상 자막 추출 " +
        std::wstring(cancelled ? L"취소" : L"완료") + L": 성공 " +
        std::to_wstring(done) + L"개, 실패 " + std::to_wstring(failed) +
        L"개 (전체 " + std::to_wstring(ui.files.size()) + L"개)" + detail;
    if (applied) summary += L"\n재생 중인 파일이라 바로 적용했습니다.";
    summary += L"\n파일/옵션을 바꿔 '다시 추출'로 다시 진행할 수 "
               L"있습니다.";
    WhisperUiLog(ui, summary);
    if (ui.label) SetWindowTextW(ui.label, summary.c_str());
    if (ui.hideBtn) ShowWindow(ui.hideBtn, SW_HIDE);
    if (ui.cancelBtn) {
        SetWindowTextW(ui.cancelBtn, L"닫기");
        EnableWindow(ui.cancelBtn, TRUE);
    }
    // Rerun controls back on (v2.0.25): pick other files / change
    // options and press 다시 변환 without closing the window.
    WhisperUiSetControlsEnabled(ui, false);
    // Single-file translation offer (same as before) when the speech
    // language differs from the saved target: a button in this
    // window, or straight into translation when auto-translate is on.
    bool offer = ui.files.size() == 1 && firstDone &&
                 !firstDone->detectedLang.empty() &&
                 firstDone->detectedLang != BaseLangCode(g_set.translateLang);
    if (offer && g_set.whisperAutoTranslate && !g_closeAfterJobs) {
        std::wstring saved = firstDone->savedPath;
        std::wstring media = firstDone->mediaPath;
        std::string lang =
            firstDone->detectedLang == "zh" ? "zh-CN" : firstDone->detectedLang;
        if (ui.dlg) DestroyWindow(ui.dlg);
        StartSubtitleTranslationFromFile(g_main, saved, media, lang);
        return;
    }
    if (offer && ui.translateBtn) {
        ui.offerSavedPath = firstDone->savedPath;
        ui.offerMediaPath = firstDone->mediaPath;
        ui.offerLang =
            firstDone->detectedLang == "zh" ? "zh-CN" : firstDone->detectedLang;
        SetWindowTextW(ui.translateBtn,
                       (LangLabelForTarget(g_set.translateLang) +
                        L"로 번역")
                           .c_str());
        ShowWindow(ui.translateBtn, SW_SHOW);
    }
    if (ui.dlg && !IsWindowVisible(ui.dlg))
        ShowWindow(ui.dlg, SW_SHOWNOACTIVATE);
    MaybeCloseAfterJobs();
}
// The one extraction entry (v2.0.26): open the extraction window
// with the currently playing file preselected (empty selection when
// nothing is playing, so the user picks a file there), adjust
// options in the window, and press 추출 시작. No separate
// current-file / pick-file / per-model menu items anymore. While a
// job runs this just reopens its progress window; an already-open
// idle window is brought forward without clobbering the selection
// or options the user set there.
static void OpenWhisperWindow(HWND owner) {
    if (g_whisperRunning || g_subTranslating) {
        ShowProgressWindow();
        SetStatusNote(g_whisperRunning
                          ? L"음성인식 자막을 이미 생성 중입니다."
                          : L"자막 번역이 진행 중입니다. 끝난 뒤 추출할 "
                            L"수 있습니다.");
        return;
    }
    if (g_whisperUi && g_whisperUi->dlg &&
        IsWindow(g_whisperUi->dlg) && IsWindowVisible(g_whisperUi->dlg)) {
        ShowModelessWindow(g_whisperUi->dlg);
        return;
    }
    std::wstring playing;
    {
        std::lock_guard<std::mutex> lk(g_st.mu);
        if (g_st.hasFile) playing = g_st.file;
    }
    std::vector<std::wstring> files;
    if (!playing.empty()) {
        files = {playing};
    } else if (g_whisperUi && g_whisperUi->dlg &&
               IsWindow(g_whisperUi->dlg)) {
        files = g_whisperUi->files;  // keep hidden window's selection
    }
    StartWhisperForFiles(owner, files, "", false);
}

// ---------- subtitle menu expansion (v2.0.13) ----------
// User request 2026-12-21: 자막 메뉴에 탐색기, 소리로 자막 추출,
// 일괄 번역, 수정된 자막 저장. Everything here is wired to a real
// action from both the right-click 자막 menu and the main-bar CC menu.

// explorer.exe argument that opens the folder with the file selected.
static std::wstring ExplorerSelectArgs(const std::wstring& path) {
    return L"/select,\"" + path + L"\"";
}
// What the 탐색기 item points at: the selected external subtitle file
// when there is one, otherwise the media file itself.
static std::wstring CurrentSubtitleOrMediaPath() {
    RefreshTracks();
    const Track* t = SelectedSubTrack();
    if (t && t->external) {
        std::wstring p = Utf8ToWide(t->externalFilename);
        if (!p.empty() && FileExists(p)) return p;
    }
    std::lock_guard<std::mutex> lk(g_st.mu);
    return g_st.hasFile ? g_st.file : std::wstring();
}
static void OpenSubtitleFolderInExplorer() {
    std::wstring path = CurrentSubtitleOrMediaPath();
    if (path.empty() || !FileExists(path)) {
        SetStatusNote(L"탐색기로 열 파일이 없습니다. 먼저 영상 파일을 열어주세요.");
        return;
    }
    HINSTANCE r = ShellExecuteW(g_main, L"open", L"explorer.exe",
                                ExplorerSelectArgs(path).c_str(), nullptr,
                                SW_SHOWNORMAL);
    if ((INT_PTR)r <= 32)
        SetStatusNote(L"탐색기를 열지 못했습니다: " + path);
    else
        SetStatusNote(L"탐색기로 열었습니다: " + path);
}

// Load the currently selected text subtitle's cues (external file or
// embedded track). Returns "" on success or an 안내 message.
static std::wstring LoadCurrentSubtitleCues(std::vector<SubCue>& cues,
                                            std::wstring& sourcePath,
                                            std::wstring& mediaPath,
                                            std::string& langHint) {
    RefreshTracks();
    const Track* trackPtr = SelectedSubTrack();
    {
        std::lock_guard<std::mutex> lk(g_st.mu);
        mediaPath = g_st.hasFile ? g_st.file : std::wstring();
    }
    sourcePath.clear();
    langHint.clear();
    if (mediaPath.empty() || !trackPtr)
        return L"선택된 자막이 없습니다. 내장 자막(CC)을 켜고 텍스트 자막 "
               L"트랙을 선택한 뒤 다시 눌러주세요.";
    Track track = *trackPtr;
    if (IsImageSubCodec(track.codec))
        return L"이미지 자막(PGS/VobSub)은 텍스트가 없어 저장/편집할 수 "
               L"없습니다. 텍스트 자막 트랙을 선택해주세요.";
    langHint = TrackLangToSource(track.lang);
    if (track.external) {
        sourcePath = Utf8ToWide(track.externalFilename);
        if (sourcePath.empty() || !FileExists(sourcePath))
            return L"외부 자막 파일을 찾을 수 없습니다: " + sourcePath;
        cues = LoadSubtitleFileCues(sourcePath);
    } else {
        std::wstring tmp = TempSrtPath();
        if (!ConvertSubToSrt(mediaPath, track.ffIndex, tmp)) {
            DeleteFileW(tmp.c_str());
            return L"내장 자막을 추출하지 못했습니다. 텍스트 자막 트랙인지 "
                   L"확인해주세요. (코덱: " +
                   Utf8ToWide(track.codec) + L")";
        }
        cues = ParseSrt(ReadWholeFileUtf8(tmp));
        DeleteFileW(tmp.c_str());
    }
    if (cues.empty())
        return L"자막에서 텍스트를 찾지 못했습니다.";
    return L"";
}
// Menu label + enabled state for 수정된 자막 저장.
static void SubSaveMenuState(std::wstring& label, bool& enabled) {
    label = L"수정된 자막 저장";
    enabled = false;
    RefreshTracks();
    const Track* t = SelectedSubTrack();
    if (!t) {
        label += L" (선택된 자막 없음)";
        return;
    }
    if (IsImageSubCodec(t->codec)) {
        label = L"수정된 자막 저장 (이미지 자막은 불가)";
        return;
    }
    enabled = true;
}
// Save-as dialog (SMI first = default format). The default name is
// <파일이름>.smi and the dialog opens in that file's folder, so the
// user can keep the name or type any other name (v2.0.28).
// OFN_OVERWRITEPROMPT asks again if the chosen name exists.
// Returns false on cancel.
static bool PickSaveSubtitlePath(HWND owner,
                                 const std::wstring& defaultName,
                                 std::wstring& outPath,
                                 const std::wstring& initialDir) {
    std::vector<wchar_t> buf(4096, L'\0');
    wcsncpy_s(buf.data(), buf.size(), defaultName.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner ? owner : g_main;
    ofn.lpstrFilter = L"SMI 자막 (*.smi)\0*.smi\0SRT 자막 (*.srt)\0*.srt\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = (DWORD)buf.size();
    ofn.lpstrInitialDir = initialDir.empty() ? nullptr : initialDir.c_str();
    ofn.lpstrDefExt = L"smi";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    if (!GetSaveFileNameW(&ofn)) return false;
    outPath = buf.data();
    // Honour the chosen filter when the name has no subtitle extension.
    if (!IsSubtitleFile(outPath))
        outPath += ofn.nFilterIndex == 2 ? L".srt" : L".smi";
    return true;
}
// Apply a just-saved subtitle and, when the delay was baked into the
// file, reset the player delay so it is not applied twice.
static void ApplySavedSubtitle(const std::wstring& path, bool delayBaked) {
    g_set.ccOn = true;
    if (delayBaked && g_set.subDelayMs != 0) g_set.subDelayMs = 0;
    SaveSettings();
    ApplyMpvSettings();
    g_mpv.Cmd({"sub-add", WideToUtf8(path), "select"});
    g_externalSubAdded = true;
    RefreshTracks();
    if (g_main) RefreshUi();
}
// Shared save path for the menu items and the editor. format is
// "smi"/"srt" for a direct save, or "" for 다른 이름으로 저장 (save
// dialog). Default name is always <영상 파일이름>.smi/.srt next to
// the media file (v2.0.28) — even when the source subtitle was
// movie.en.srt, no .en/.ko suffix is carried over. An existing
// target asks overwrite / other name / cancel. Returns true when a
// file was saved.
static bool DoSaveEditedSubtitle(HWND owner,
                                 const std::vector<SubCue>& cues,
                                 const std::wstring& sourcePath,
                                 const std::wstring& mediaPath,
                                 const std::string& langHint,
                                 const std::string& format,
                                 long long delayMs,
                                 std::wstring& savedPath) {
    HWND anchor = owner ? owner : g_main;
    (void)sourcePath;  // naming follows the media file, not the source
    std::wstring base = !mediaPath.empty() ? mediaPath : sourcePath;
    std::wstring target;
    if (format.empty()) {
        std::wstring defPath = DefaultSubtitlePath(base);
        if (!PickSaveSubtitlePath(anchor, BaseName(defPath), target,
                                  DirName(defPath)))
            return false;  // cancelled: not an error
    } else {
        std::wstring defPath = DefaultSubtitlePath(base, format);
        if (!ResolveSubtitleSavePath(anchor, defPath, target)) {
            SetStatusNote(L"자막 저장을 취소했습니다 (기존 파일 유지): " +
                          defPath);
            return false;
        }
    }
    std::string lang = langHint.empty() ? "ko" : langHint;
    if (!SaveEditedSubtitleFile(target, cues, delayMs, lang)) {
        std::wstring msg = L"자막 파일을 저장하지 못했습니다: " + target;
        SetStatusNote(msg);
        return false;
    }
    savedPath = target;
    return true;
}
static void TellSubtitleSaved(HWND owner, const std::wstring& path,
                              long long delayMs, size_t cueCount) {
    wchar_t delayNote[96] = {};
    if (delayMs != 0)
        swprintf(delayNote, 96,
                 L"지연 %+.2f초를 자막 파일에 적용했고, 플레이어 지연은 "
                 L"0초로 되돌렸습니다.\n",
                 delayMs / 1000.0);
    std::wstring msg = L"수정된 자막을 저장하고 적용했습니다.\n" + path +
                       L"\n자막 " + std::to_wstring(cueCount) + L"줄\n" +
                       delayNote;
    (void)owner;
    // No modal completion box (v2.0.18): status line carries it.
    SetStatusNote(L"수정된 자막을 저장하고 적용했습니다: " + path +
                  L" (자막 " + std::to_wstring(cueCount) + L"줄)" +
                  (delayMs != 0
                       ? L" · 지연 적용, 플레이어 지연 0초로 복귀"
                       : L""));
}
// Menu: 지연 적용 저장 (SMI/SRT) / 다른 이름으로 저장.
static void SaveEditedSubtitle(HWND owner, const std::string& format) {
    std::vector<SubCue> cues;
    std::wstring sourcePath, mediaPath;
    std::string langHint;
    std::wstring err =
        LoadCurrentSubtitleCues(cues, sourcePath, mediaPath, langHint);
    if (!err.empty()) {
        SetStatusNote(err);
        return;
    }
    long long delayMs = g_set.subDelayMs;
    std::wstring savedPath;
    if (!DoSaveEditedSubtitle(owner, cues, sourcePath, mediaPath, langHint,
                              format, delayMs, savedPath))
        return;
    ApplySavedSubtitle(savedPath, delayMs != 0);
    TellSubtitleSaved(owner, savedPath, delayMs, cues.size());
}

// ---- subtitle editor (자막 편집기: 줄 수정 + 싱크 조절 + 저장) ----
// Menu: inside 자막 submenu / CC menu (v2.0.28). Window opens in front of the
// video (until the user clicks the video to raise it), double-click
// a cue to seek the video there, sync buttons apply to the playing
// subtitle immediately (mpv sub-delay), and one button aligns the
// selected cue to the current video position.
enum {
    ID_SUBEDIT_LIST = 5101, ID_SUBEDIT_EDIT, ID_SUBEDIT_APPLY,
    ID_SUBEDIT_SAVE_SMI, ID_SUBEDIT_SAVE_SRT, ID_SUBEDIT_SAVE_AS,
    ID_SUBEDIT_DELAY, ID_SUBEDIT_CLOSE,
    ID_SUBEDIT_SYNC_M1000, ID_SUBEDIT_SYNC_M500, ID_SUBEDIT_SYNC_M100,
    ID_SUBEDIT_SYNC_P100, ID_SUBEDIT_SYNC_P500, ID_SUBEDIT_SYNC_P1000,
    ID_SUBEDIT_SYNC_RESET, ID_SUBEDIT_SYNC_ALIGN,
    ID_SUBEDIT_SYNC_VALUE, ID_SUBEDIT_SYNC_STATUS
};
struct SubEditUi {
    std::vector<SubCue> cues;
    std::wstring sourcePath, mediaPath;
    std::string langHint;
    HWND dlg = nullptr, list = nullptr, edit = nullptr, delayCheck = nullptr;
    HWND syncValue = nullptr, syncStatus = nullptr;
    HFONT font = nullptr;
    int current = -1;
    bool saved = false;
    bool delayBaked = false;
    long long savedDelayMs = 0;
    std::wstring savedPath;
};
static SubEditUi* g_subEditUi = nullptr;
static std::shared_ptr<SubEditUi> g_subEditUiPtr;
// Pure sync math (selftested): positive delay = subtitle shows later
// (mpv sub-delay). Effective display time = cue start + delay.
// Aligning a cue to the video position sets delay = pos - cueStart.
static long long SubSyncAlignMs(long long cueStartMs, double posSec) {
    long long ms = llround(posSec * 1000.0) - cueStartMs;
    return std::clamp(ms, -(long long)kSubDelayLimitMs,
                      (long long)kSubDelayLimitMs);
}
static double CueEffectiveSec(long long cueStartMs, long long delayMs) {
    return std::max(0LL, cueStartMs + delayMs) / 1000.0;
}
static std::wstring FormatClockMs(long long ms) {
    wchar_t b[40];
    long long a = ms < 0 ? -ms : ms;
    swprintf(b, 40, L"%s%02lld:%02lld:%02lld.%03lld", ms < 0 ? L"-" : L"",
             a / 3600000, (a / 60000) % 60, (a / 1000) % 60, a % 1000);
    return b;
}
static bool CueStartMs(const SubCue& cue, long long& startMs) {
    long long endMs = 0;
    return ParseSrtTimingMs(cue.timing, startMs, endMs);
}
// List labels show the EFFECTIVE time (cue start + current sync), so
// pressing a sync button visibly moves every line.
static std::wstring SubEditListLabel(const SubCue& cue) {
    long long startMs = 0;
    CueStartMs(cue, startMs);
    long long effMs = startMs + g_set.subDelayMs;
    wchar_t head[40];
    long long a = effMs < 0 ? -effMs : effMs;
    swprintf(head, 40, L"[%s%02lld:%02lld:%02lld] ", effMs < 0 ? L"-" : L"",
             a / 3600000, (a / 60000) % 60, (a / 1000) % 60);
    return std::wstring(head) + Utf8ToWide(cue.text);
}
static void SubEditRefreshItem(SubEditUi* ui, int index) {
    if (!ui->list || index < 0 || index >= (int)ui->cues.size()) return;
    SendMessageW(ui->list, LB_DELETESTRING, index, 0);
    std::wstring label = SubEditListLabel(ui->cues[index]);
    SendMessageW(ui->list, LB_INSERTSTRING, index, (LPARAM)label.c_str());
    SendMessageW(ui->list, LB_SETCURSEL, index, 0);
}
static void SubEditRefreshAllLabels(SubEditUi* ui) {
    if (!ui->list) return;
    int sel = (int)SendMessageW(ui->list, LB_GETCURSEL, 0, 0);
    int top = (int)SendMessageW(ui->list, LB_GETTOPINDEX, 0, 0);
    SendMessageW(ui->list, WM_SETREDRAW, FALSE, 0);
    SendMessageW(ui->list, LB_RESETCONTENT, 0, 0);
    for (auto& cue : ui->cues) {
        std::wstring label = SubEditListLabel(cue);
        SendMessageW(ui->list, LB_ADDSTRING, 0, (LPARAM)label.c_str());
    }
    if (sel >= 0) SendMessageW(ui->list, LB_SETCURSEL, sel, 0);
    if (top > 0) SendMessageW(ui->list, LB_SETTOPINDEX, top, 0);
    SendMessageW(ui->list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(ui->list, nullptr, TRUE);
}
// Write the edit box back into the current cue (no-op when unchanged
// or cleared). Returns true when the cue text changed.
static bool SubEditCommit(SubEditUi* ui) {
    if (!ui || ui->current < 0 || ui->current >= (int)ui->cues.size() ||
        !ui->edit)
        return false;
    int len = GetWindowTextLengthW(ui->edit);
    std::vector<wchar_t> buf((size_t)len + 1, L'\0');
    GetWindowTextW(ui->edit, buf.data(), len + 1);
    std::string text = WideToUtf8(buf.data());
    if (StripSubTags(text) == ui->cues[ui->current].text) return false;
    if (!ApplyCueEdit(ui->cues, (size_t)ui->current, text)) return false;
    SubEditRefreshItem(ui, ui->current);
    return true;
}
static void SubEditLoadCurrent(SubEditUi* ui, int index) {
    ui->current = index;
    if (ui->edit && index >= 0 && index < (int)ui->cues.size())
        SetWindowTextW(ui->edit,
                       Utf8ToWide(ui->cues[index].text).c_str());
}
static void SubEditSetStatus(SubEditUi* ui, const std::wstring& text) {
    if (ui->syncStatus) SetWindowTextW(ui->syncStatus, text.c_str());
    SetStatusNote(text);
}
// Refresh the sync value label + bake checkbox after a sync change.
static void SubEditUpdateSyncUi(SubEditUi* ui) {
    int ms = g_set.subDelayMs;
    wchar_t value[128];
    if (ms == 0)
        swprintf(value, 128, L"현재 싱크 0.00초 (조정 없음)");
    else
        swprintf(value, 128, L"현재 싱크 %+.2f초 (자막이 %.2f초 %s)",
                 ms / 1000.0, std::abs(ms) / 1000.0,
                 ms > 0 ? L"늦게 나옴" : L"먼저 나옴");
    if (ui->syncValue) SetWindowTextW(ui->syncValue, value);
    if (ui->delayCheck) {
        wchar_t label[160];
        swprintf(label, 160,
                 L"현재 자막 싱크(%+.2f초)를 파일에 적용해서 저장",
                 ms / 1000.0);
        SetWindowTextW(ui->delayCheck, label);
        SendMessageW(ui->delayCheck, BM_SETCHECK,
                     ms != 0 ? BST_CHECKED : BST_UNCHECKED, 0);
    }
}
// Apply a new sync offset to the playing video right away (mpv
// sub-delay via SetSubDelayMs), refresh list times + labels.
static void SubEditApplySync(SubEditUi* ui, int newMs,
                             const std::wstring& how) {
    int applied = SetSubDelayMs(newMs);
    SubEditRefreshAllLabels(ui);
    SubEditUpdateSyncUi(ui);
    wchar_t note[256];
    swprintf(note, 256, L"%s → 자막 싱크 %+.2f초, 영상에 바로 적용됨",
             how.c_str(), applied / 1000.0);
    SubEditSetStatus(ui, note);
}
// Double-click a cue: move the video to that cue's effective time
// (original start + current sync offset).
static void SubEditSeekToCue(SubEditUi* ui, int index) {
    if (index < 0 || index >= (int)ui->cues.size()) return;
    long long startMs = 0;
    if (!CueStartMs(ui->cues[index], startMs)) return;
    double target = CueEffectiveSec(startMs, g_set.subDelayMs);
    SeekTo(target);
    wchar_t note[256];
    swprintf(note, 256,
             L"자막 위치로 이동: 자막 %s + 싱크 %+.2f초 = 영상 %s",
             FormatClockMs(startMs).c_str(), g_set.subDelayMs / 1000.0,
             FormatClockMs(llround(target * 1000.0)).c_str());
    SubEditSetStatus(ui, note);
}
// Align button: the selected cue should appear at the video's
// current position, so delay = currentPos - cueStart.
static void SubEditAlignToCurrent(SubEditUi* ui) {
    int index = ui->current;
    if (index < 0 || index >= (int)ui->cues.size()) {
        SubEditSetStatus(ui, L"먼저 맞출 자막 줄을 선택하세요");
        return;
    }
    long long startMs = 0;
    if (!CueStartMs(ui->cues[index], startMs)) return;
    double pos = g_mpv.GetDouble("time-pos", 0);
    long long wantMs = llround(pos * 1000.0) - startMs;
    long long appliedMs = SubSyncAlignMs(startMs, pos);
    wchar_t how[320];
    swprintf(how, 320,
             L"선택 자막 %s를 현재 영상 %s에 맞춤 (계산: %.3f - %.3f = "
             L"%+.2f초%s)",
             FormatClockMs(startMs).c_str(),
             FormatClockMs(llround(pos * 1000.0)).c_str(), pos,
             startMs / 1000.0, appliedMs / 1000.0,
             wantMs != appliedMs ? L", 허용 범위 ±60초로 제한됨" : L"");
    SubEditApplySync(ui, (int)appliedMs, how);
}
static void SubEditSave(SubEditUi* ui, const std::string& format) {
    SubEditCommit(ui);
    bool bake = ui->delayCheck &&
                SendMessageW(ui->delayCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
    long long delayMs = bake ? g_set.subDelayMs : 0;
    std::wstring savedPath;
    if (!DoSaveEditedSubtitle(ui->dlg, ui->cues, ui->sourcePath,
                              ui->mediaPath, ui->langHint, format, delayMs,
                              savedPath))
        return;  // cancelled/failed: editor stays open
    ui->saved = true;
    ui->delayBaked = delayMs != 0;
    ui->savedDelayMs = delayMs;
    ui->savedPath = savedPath;
    DestroyWindow(ui->dlg);
}
// Bring a modeless window in front of the main (video) window without
// making it permanently always-on-top: plain HWND_TOP + foreground.
// Only when the user turned on 항상 위에 for the main window does the
// editor join the topmost band (otherwise it could never come in
// front); WM_ACTIVATE below drops it back out when the video is
// clicked, so clicking the video raises the video again (v2.0.27).
static void BringModelessToFront(HWND dlg) {
    if (!dlg || !IsWindow(dlg)) return;
    if (IsIconic(dlg)) ShowWindow(dlg, SW_RESTORE);
    bool mainTopmost =
        g_main && (GetWindowLongPtrW(g_main, GWL_EXSTYLE) &
                   WS_EX_TOPMOST) != 0;
    SetWindowPos(dlg, mainTopmost ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(dlg);
    BringWindowToTop(dlg);
}
static LRESULT CALLBACK SubEditProc(HWND hwnd, UINT msg, WPARAM wp,
                                    LPARAM lp) {
    SubEditUi* ui = g_subEditUi;
    switch (msg) {
    EP_DLG_CTLCOLOR_CASES
    case WM_ACTIVATE:
        // Losing activation (e.g. the user clicked the video): leave
        // the topmost band so the video can come in front. Gaining
        // it while the main window is always-on-top: rejoin so the
        // editor can come in front again. Never permanent.
        if (LOWORD(wp) == WA_INACTIVE) {
            if (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST)
                SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        } else if (g_main &&
                   (GetWindowLongPtrW(g_main, GWL_EXSTYLE) &
                    WS_EX_TOPMOST)) {
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        break;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (!ui) return 0;
        if (id == ID_SUBEDIT_LIST) {
            int sel = (int)SendMessageW(ui->list, LB_GETCURSEL, 0, 0);
            if (HIWORD(wp) == LBN_SELCHANGE) {
                if (sel >= 0 && sel != ui->current) {
                    SubEditCommit(ui);  // keep the edit we are leaving
                    SubEditLoadCurrent(ui, sel);
                }
            } else if (HIWORD(wp) == LBN_DBLCLK && sel >= 0) {
                if (sel != ui->current) {
                    SubEditCommit(ui);
                    SubEditLoadCurrent(ui, sel);
                }
                SubEditSeekToCue(ui, sel);
            }
            return 0;
        }
        static const struct { int id; int deltaMs; } kSyncBtns[] = {
            {ID_SUBEDIT_SYNC_M1000, -1000}, {ID_SUBEDIT_SYNC_M500, -500},
            {ID_SUBEDIT_SYNC_M100, -100},   {ID_SUBEDIT_SYNC_P100, 100},
            {ID_SUBEDIT_SYNC_P500, 500},    {ID_SUBEDIT_SYNC_P1000, 1000},
        };
        for (auto& b : kSyncBtns) {
            if (id == b.id) {
                wchar_t how[96];
                swprintf(how, 96, L"싱크 %+.1f초 버튼",
                         b.deltaMs / 1000.0);
                SubEditApplySync(ui, g_set.subDelayMs + b.deltaMs, how);
                return 0;
            }
        }
        switch (id) {
        case ID_SUBEDIT_SYNC_RESET:
            SubEditApplySync(ui, 0, L"싱크 초기화");
            break;
        case ID_SUBEDIT_SYNC_ALIGN:
            SubEditAlignToCurrent(ui);
            break;
        case ID_SUBEDIT_APPLY: {
            bool changed = SubEditCommit(ui);
            SubEditSetStatus(
                ui, changed
                        ? L"자막 줄을 수정했습니다 (저장해야 파일에 반영됩니다)"
                        : L"바뀐 내용이 없습니다");
            break;
        }
        case ID_SUBEDIT_SAVE_SMI: SubEditSave(ui, "smi"); break;
        case ID_SUBEDIT_SAVE_SRT: SubEditSave(ui, "srt"); break;
        case ID_SUBEDIT_SAVE_AS: SubEditSave(ui, ""); break;
        case ID_SUBEDIT_CLOSE:
        case IDCANCEL: DestroyWindow(hwnd); break;
        }
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: {
        // Modeless editor (v2.0.18): apply a saved subtitle here,
        // where the old modal loop used to do it after closing.
        bool saved = ui && ui->saved;
        std::wstring savedPath = saved ? ui->savedPath : L"";
        bool delayBaked = saved && ui->delayBaked;
        long long savedDelayMs = saved ? ui->savedDelayMs : 0;
        size_t cueCount = ui ? ui->cues.size() : 0;
        if (ui && ui->font) DeleteObject(ui->font);
        g_subEditUi = nullptr;
        g_subEditUiPtr.reset();
        if (saved) {
            ApplySavedSubtitle(savedPath, delayBaked);
            TellSubtitleSaved(g_main, savedPath, savedDelayMs, cueCount);
        }
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void OpenSubtitleEditor(HWND owner) {
    HWND anchor = owner ? owner : g_main;
    if (g_subEditUi && g_subEditUi->dlg && IsWindow(g_subEditUi->dlg)) {
        BringModelessToFront(g_subEditUi->dlg);
        if (g_subEditUi->list) SetFocus(g_subEditUi->list);
        return;
    }
    std::vector<SubCue> cues;
    std::wstring sourcePath, mediaPath;
    std::string langHint;
    std::wstring err =
        LoadCurrentSubtitleCues(cues, sourcePath, mediaPath, langHint);
    if (!err.empty()) {
        SetStatusNote(err);
        return;
    }
    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool registered = false;
    if (!registered) {
        registered = true;
        WNDCLASSW wc{};
        wc.lpfnWndProc = SubEditProc;
        wc.hInstance = inst;
        wc.lpszClassName = L"EasyPlayerSubEdit";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = DialogBrush();
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        RegisterClassW(&wc);
    }
    auto uiPtr = std::make_shared<SubEditUi>();
    SubEditUi& ui = *uiPtr;
    ui.cues = cues;
    ui.sourcePath = sourcePath;
    ui.mediaPath = mediaPath;
    ui.langHint = langHint;
    g_subEditUiPtr = uiPtr;
    g_subEditUi = &ui;
    const int w = 780, h = 640;  // client size at 96 DPI
    int dpi = 96;
    HWND dlg = CreateClientDialog(L"EasyPlayerSubEdit", L"자막 편집기", w,
                                  h, anchor, inst, &dpi, WS_MINIMIZEBOX,
                                  true);
    auto S = [dpi](int v) { return DpiScale(v, dpi); };
    HFONT font = MakeDpiFont(dpi);
    ui.font = font;
    if (!dlg) {
        g_subEditUi = nullptr;
        g_subEditUiPtr.reset();
        SetStatusNote(L"자막 편집 창을 열지 못했습니다.");
        return;
    }
    ui.dlg = dlg;
    auto mk = [&](const wchar_t* cls, const std::wstring& text, DWORD style,
                  int cx, int cy, int cw, int ch, int id) {
        HWND c = CreateWindowExW(0, cls, text.c_str(),
                                 WS_CHILD | WS_VISIBLE | style, S(cx), S(cy),
                                 S(cw), S(ch), dlg, (HMENU)(intptr_t)id,
                                 inst, nullptr);
        if (font) SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
        return c;
    };
    mk(L"STATIC",
       L"줄 더블클릭 = 영상을 그 자막 위치로 이동 · 싱크 버튼은 영상에 "
       L"바로 적용됩니다.",
       0, 20, 14, w - 40, 22, 0);
    ui.list = mk(L"LISTBOX", L"",
                 WS_BORDER | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                 20, 42, w - 40, 292, ID_SUBEDIT_LIST);
    for (auto& cue : ui.cues) {
        std::wstring label = SubEditListLabel(cue);
        SendMessageW(ui.list, LB_ADDSTRING, 0, (LPARAM)label.c_str());
    }
    mk(L"STATIC", L"선택한 줄:", 0, 20, 342, 90, 22, 0);
    ui.edit = mk(L"EDIT", L"",
                 WS_BORDER | ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL |
                     WS_TABSTOP,
                 20, 366, w - 40, 52, ID_SUBEDIT_EDIT);
    // Sync controls (v2.0.27): whole-subtitle offset, applied live.
    mk(L"STATIC", L"자막 싱크 조절 (전체 자막):", 0, 20, 428, 220, 22, 0);
    ui.syncValue = mk(L"STATIC", L"", SS_RIGHT, w - 320, 428, 300, 22,
                      ID_SUBEDIT_SYNC_VALUE);
    {
        static const struct { const wchar_t* label; int id; } kBtns[] = {
            {L"-1초", ID_SUBEDIT_SYNC_M1000},
            {L"-0.5초", ID_SUBEDIT_SYNC_M500},
            {L"-0.1초", ID_SUBEDIT_SYNC_M100},
            {L"+0.1초", ID_SUBEDIT_SYNC_P100},
            {L"+0.5초", ID_SUBEDIT_SYNC_P500},
            {L"+1초", ID_SUBEDIT_SYNC_P1000},
            {L"초기화", ID_SUBEDIT_SYNC_RESET},
        };
        int x = 20;
        for (auto& b : kBtns) {
            mk(L"BUTTON", b.label, BS_PUSHBUTTON | WS_TABSTOP, x, 452,
               98, 34, b.id);
            x += 98 + 9;
        }
    }
    mk(L"BUTTON", L"선택한 자막을 현재 영상 위치에 맞추기",
       BS_PUSHBUTTON | WS_TABSTOP, 20, 494, 440, 34,
       ID_SUBEDIT_SYNC_ALIGN);
    mk(L"STATIC", L"(자막 줄을 고른 뒤, 자막이 나와야 할 장면에서 누르세요)",
       0, 472, 500, w - 492, 22, 0);
    ui.syncStatus = mk(L"STATIC", L"", SS_ENDELLIPSIS, 20, 534, w - 40, 22,
                       ID_SUBEDIT_SYNC_STATUS);
    ui.delayCheck = mk(L"BUTTON", L"", BS_AUTOCHECKBOX | WS_TABSTOP, 20,
                       560, 460, 26, ID_SUBEDIT_DELAY);
    mk(L"BUTTON", L"줄 수정 적용", BS_PUSHBUTTON | WS_TABSTOP, w - 180, 554,
       160, 32, ID_SUBEDIT_APPLY);
    mk(L"BUTTON", L"SMI로 저장", BS_PUSHBUTTON | WS_TABSTOP, 20, h - 52, 132,
       34, ID_SUBEDIT_SAVE_SMI);
    mk(L"BUTTON", L"SRT로 저장", BS_PUSHBUTTON | WS_TABSTOP, 162, h - 52,
       132, 34, ID_SUBEDIT_SAVE_SRT);
    mk(L"BUTTON", L"다른 이름으로 저장…", BS_PUSHBUTTON | WS_TABSTOP, 304,
       h - 52, 190, 34, ID_SUBEDIT_SAVE_AS);
    mk(L"BUTTON", L"닫기", BS_PUSHBUTTON | WS_TABSTOP, w - 150, h - 52, 130,
       34, ID_SUBEDIT_CLOSE);
    if (!ui.cues.empty()) {
        SendMessageW(ui.list, LB_SETCURSEL, 0, 0);
        SubEditLoadCurrent(&ui, 0);
    }
    SubEditUpdateSyncUi(&ui);
    // Modeless (v2.0.18) + in front of the video until the user
    // clicks the video to raise it (v2.0.27).
    BringModelessToFront(dlg);
    UpdateWindow(dlg);
    SetFocus(ui.list);
}
// ---- batch subtitle translation (일괄 번역) ----
struct BatchItemResult {
    std::wstring input;
    std::wstring output;   // saved path when state == 1
    std::wstring message;  // skip/fail reason
    int state = 3;  // 1 done, 4 already target, 5 overwrite skipped,
                    // 3 fail, 2 cancel
};
// Translate every file in order with the same job as the single-file
// translation. Output name is <파일이름>.smi next to each source
// (v2.0.28, no .ko/.translated suffix). The GUI resolves each
// output beforehand (overwrite / other name / skip, empty entry =
// skipped); with no resolved outputs (CLI) an already-existing
// default name is skipped instead of silently overwritten.
// Already-target files are skipped (state 4), failures are
// reported per file and never stop the rest of the batch.
static std::vector<BatchItemResult> RunBatchTranslate(
    const std::vector<std::wstring>& files, const std::string& target,
    const std::string& sourceSetting, const std::string& format,
    std::atomic<bool>& cancel,
    const std::function<void(int, const std::wstring&)>& progress,
    const std::vector<std::wstring>& outputs = {}) {
    std::vector<BatchItemResult> results;
    int total = (int)files.size();
    for (int i = 0; i < total; i++) {
        BatchItemResult r;
        r.input = files[i];
        if (cancel) {
            r.state = 2;
            r.message = L"취소됨";
            results.push_back(r);
            break;
        }
        auto report = [&](int filePct, const std::wstring& text) {
            if (!progress) return;
            int pct = total ? (i * 100 + std::clamp(filePct, 0, 100)) / total
                            : 100;
            progress(pct, L"일괄 번역 " + std::to_wstring(i + 1) + L"/" +
                              std::to_wstring(total) + L" · " +
                              BaseName(files[i]) + L"\n" + text);
        };
        std::wstring chosenOutput =
            i < (int)outputs.size() ? outputs[i]
                                    : DefaultSubtitlePath(files[i], format);
        if (chosenOutput.empty() ||
            (outputs.empty() && FileExists(chosenOutput))) {
            r.state = 5;
            r.message = L"기존 파일이 있어 건너뜀: " +
                        DefaultSubtitlePath(files[i], format);
            results.push_back(r);
            continue;
        }
        report(0, L"자막 파일 읽는 중…");
        std::vector<SubCue> cues = LoadSubtitleFileCues(files[i]);
        if (cues.empty()) {
            r.state = 3;
            r.message = L"자막 텍스트를 읽지 못했습니다";
            results.push_back(r);
            continue;
        }
        SubTranslateJob job;
        job.keepChromeAlive = i + 1 < total;
        job.cues = cues;
        job.mediaPath = files[i];
        job.target = target;
        job.sourceSetting = sourceSetting;
        job.outputPath = chosenOutput;
        int lastPct = 0;
        job.progress = [&](int pct, const std::wstring& text) {
            if (cancel) job.cancel = true;
            lastPct = std::max(lastPct, pct);
            report(lastPct, text);
        };
        RunSubTranslateJob(job);
        r.state = job.state;
        r.output = job.savedPath;
        r.message = job.message;
        results.push_back(r);
        if (job.state == 2) break;  // cancelled mid-file
    }
    if (progress && !cancel) progress(100, L"일괄 번역 완료");
    return results;
}
struct BatchTranslateUi {
    std::vector<std::wstring> files;
    std::vector<BatchItemResult> results;
    std::atomic<bool> cancel{false};
    HWND dlg = nullptr, label = nullptr, bar = nullptr;
    HWND hideBtn = nullptr, cancelBtn = nullptr;
    HFONT font = nullptr;
    std::thread worker;
    std::wstring targetLabel;
    std::mutex mu;
    int percent = 0;
    std::wstring text;
    bool finished = false;
    bool summaryShown = false;
};
static BatchTranslateUi* g_batchUi = nullptr;
static std::shared_ptr<BatchTranslateUi> g_batchUiPtr;
static void FinishBatchUi(BatchTranslateUi& ui);  // fwd
static LRESULT CALLBACK BatchTranslateProc(HWND hwnd, UINT msg, WPARAM wp,
                                           LPARAM lp) {
    BatchTranslateUi* ui = g_batchUi;
    switch (msg) {
    EP_DLG_CTLCOLOR_CASES
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (!ui) return 0;
        if (id == ID_PROGRESS_HIDE) {
            ShowWindow(hwnd, SW_HIDE);
            SetStatusNote(L"일괄 번역은 계속 진행 중입니다. 자막 메뉴의 "
                          L"'번역 진행 창 다시 열기'로 볼 수 있습니다.");
        } else if (id == IDCANCEL) {
            if (ui->summaryShown) {
                DestroyWindow(hwnd);
            } else {
                ui->cancel = true;
                if (ui->label)
                    SetWindowTextW(
                        ui->label,
                        L"취소 중… (지금 파일이 끝나면 멈춥니다)");
                EnableWindow(GetDlgItem(hwnd, IDCANCEL), FALSE);
            }
        }
        return 0;
    }
    case WM_CLOSE:
        if (ui && !ui->summaryShown) {
            ShowWindow(hwnd, SW_HIDE);
            SetStatusNote(L"일괄 번역은 계속 진행 중입니다. 자막 메뉴의 "
                          L"'번역 진행 창 다시 열기'로 볼 수 있습니다.");
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_APP_BATCH: {
        if (!ui) return 0;
        int pct;
        std::wstring text;
        bool finished;
        {
            std::lock_guard<std::mutex> lk(ui->mu);
            pct = ui->percent;
            text = ui->text;
            finished = ui->finished;
        }
        if (ui->bar) SendMessageW(ui->bar, PBM_SETPOS, pct, 0);
        if (ui->label && !text.empty() && !ui->summaryShown)
            SetWindowTextW(ui->label, text.c_str());
        if (finished && !ui->summaryShown) FinishBatchUi(*ui);
        return 0;
    }
    case WM_DESTROY:
        if (g_progressWnd == hwnd) g_progressWnd = nullptr;
        if (ui) {
            if (ui->font) DeleteObject(ui->font);
            ui->dlg = nullptr;
        }
        g_batchUi = nullptr;
        g_batchUiPtr.reset();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void StartBatchTranslate(HWND owner,
                                const std::vector<std::wstring>& files) {
    HWND anchor = owner ? owner : g_main;
    auto tell = [&](const std::wstring& msg) { SetStatusNote(msg); };
    if (files.empty()) {
        tell(L"번역할 자막 파일이 없습니다.");
        return;
    }
    if (g_subTranslating || g_whisperRunning) {
        ShowProgressWindow();
        SetStatusNote(L"자막 번역/생성이 진행 중입니다.");
        return;
    }
    std::wstring targetLabel = LangLabelForTarget(g_set.translateLang);
    std::wstring ext = SubFormatExt(g_set.subFileFormat);
    if (!g_selfTest) {
        std::wstring ask =
            L"자막 " + std::to_wstring(files.size()) + L"개를 " +
            targetLabel + L"로 일괄 번역할까요?\n"
            L"결과는 각 파일 옆에 <파일이름>" + ext +
            L" 로 저장됩니다. 같은 이름 파일이 있으면 파일마다 "
            L"덮어쓸지/다른 이름으로 저장할지 묻습니다.\n"
            L"이미 " + targetLabel + L"인 파일은 건너뜁니다.";
        if (MessageBoxW(anchor, ask.c_str(), L"EasyPlayer",
                        MB_YESNO | MB_ICONQUESTION) != IDYES)
            return;
    }
    // Resolve every output name up front (UI thread): existing
    // <파일이름>.smi asks overwrite / other name / skip this file.
    std::vector<std::wstring> outputs;
    for (auto& f : files) {
        std::wstring def = DefaultSubtitlePath(f, g_set.subFileFormat);
        bool planned = false;
        for (auto& o : outputs)
            if (!o.empty() && _wcsicmp(o.c_str(), def.c_str()) == 0)
                planned = true;
        std::wstring chosen;
        if (ResolveSubtitleSavePath(anchor, def, chosen, planned))
            outputs.push_back(chosen);
        else
            outputs.push_back(L"");  // skipped, reported in summary
    }
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);
    HINSTANCE inst = GetModuleHandleW(nullptr);
    static bool registered = false;
    if (!registered) {
        registered = true;
        WNDCLASSW wc{};
        wc.lpfnWndProc = BatchTranslateProc;
        wc.hInstance = inst;
        wc.lpszClassName = L"EasyPlayerBatchTranslate";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = DialogBrush();
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        RegisterClassW(&wc);
    }
    auto ui = std::make_shared<BatchTranslateUi>();
    ui->files = files;
    ui->targetLabel = targetLabel;
    ui->text = L"일괄 번역 준비 중… (재생 조작은 그대로 됩니다)";
    g_batchUiPtr = ui;
    g_batchUi = ui.get();
    const int cw = 560, ch = 340;  // client size at 96 DPI
    int dpi = 96;
    HWND dlg = CreateClientDialog(
        L"EasyPlayerBatchTranslate",
        (L"자막 일괄 번역 (" + targetLabel + L")").c_str(), cw, ch, anchor,
        inst, &dpi, WS_MINIMIZEBOX, true);
    auto S = [dpi](int v) { return DpiScale(v, dpi); };
    if (!dlg) {
        g_batchUi = nullptr;
        g_batchUiPtr.reset();
        tell(L"일괄 번역 창을 열지 못했습니다.");
        return;
    }
    ui->dlg = dlg;
    g_progressWnd = dlg;
    ui->font = MakeDpiFont(dpi);
    ui->label = CreateWindowExW(0, L"STATIC", ui->text.c_str(),
                                WS_CHILD | WS_VISIBLE, S(20), S(18),
                                S(cw - 40), S(192), dlg, nullptr, inst,
                                nullptr);
    ui->bar = CreateWindowExW(0, PROGRESS_CLASSW, L"",
                              WS_CHILD | WS_VISIBLE | PBS_SMOOTH, S(20),
                              S(226), S(cw - 40), S(10), dlg, nullptr,
                              inst, nullptr);
    SendMessageW(ui->bar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
    ui->hideBtn = CreateWindowExW(
        0, L"BUTTON", L"숨기기 (계속 진행)",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, S(cw - 294),
        S(ch - 56), S(160), S(34), dlg,
        (HMENU)(intptr_t)ID_PROGRESS_HIDE, inst, nullptr);
    ui->cancelBtn = CreateWindowExW(
        0, L"BUTTON", L"취소",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, S(cw - 124),
        S(ch - 56), S(104), S(34), dlg, (HMENU)(intptr_t)IDCANCEL, inst,
        nullptr);
    if (ui->font) {
        SendMessageW(ui->label, WM_SETFONT, (WPARAM)ui->font, TRUE);
        SendMessageW(ui->hideBtn, WM_SETFONT, (WPARAM)ui->font, TRUE);
        SendMessageW(ui->cancelBtn, WM_SETFONT, (WPARAM)ui->font, TRUE);
    }
    std::string target = g_set.translateLang;
    std::string sourceSetting = g_set.subTranslateSource;
    std::string format = g_set.subFileFormat;
    g_subTranslating = true;
    ui->worker = std::thread([ui, target, sourceSetting, format, outputs]() {
        ui->results = RunBatchTranslate(
            ui->files, target, sourceSetting, format, ui->cancel,
            [ui](int pct, const std::wstring& text) {
                {
                    std::lock_guard<std::mutex> lk(ui->mu);
                    ui->percent = pct;
                    ui->text = text;
                }
                if (ui->dlg) PostMessageW(ui->dlg, WM_APP_BATCH, 0, 0);
            },
            outputs);
        {
            std::lock_guard<std::mutex> lk(ui->mu);
            ui->finished = true;
            if (!ui->cancel) ui->percent = 100;
        }
        if (ui->dlg) PostMessageW(ui->dlg, WM_APP_BATCH, 0, 0);
    });
    // Modeless + no activation (v2.0.18).
    ShowWindow(dlg, SW_SHOWNOACTIVATE);
    UpdateWindow(dlg);
    SetStatusNote(L"일괄 번역 시작 (백그라운드) — 재생 조작은 그대로 "
                  L"됩니다");
}
static void FinishBatchUi(BatchTranslateUi& ui) {
    ui.summaryShown = true;
    if (ui.worker.joinable()) ui.worker.join();
    g_subTranslating = false;
    int done = 0, skipped = 0, failed = 0;
    bool cancelled = ui.cancel;
    std::wstring detail;
    int lines = 0;
    for (auto& r : ui.results) {
        if (r.state == 1) done++;
        else if (r.state == 4 || r.state == 5) skipped++;
        else if (r.state == 2) cancelled = true;
        else failed++;
        if (lines < 12) {
            detail += L"\n";
            if (r.state == 1)
                detail += L"완료: " + BaseName(r.input) + L" → " +
                          BaseName(r.output);
            else if (r.state == 4)
                detail += L"건너뜀 (이미 " + ui.targetLabel + L"): " +
                          BaseName(r.input);
            else if (r.state == 5)
                detail += L"건너뜀 (기존 파일 유지): " +
                          BaseName(r.input);
            else if (r.state == 2)
                detail += L"취소: " + BaseName(r.input);
            else
                detail += L"실패: " + BaseName(r.input) + L" — " +
                          r.message;
            lines++;
        }
    }
    if ((int)ui.results.size() > lines)
        detail += L"\n… 외 " +
                  std::to_wstring(ui.results.size() - lines) + L"개";
    std::wstring summary =
        L"일괄 번역 " + std::wstring(cancelled ? L"취소" : L"완료") +
        L": 성공 " + std::to_wstring(done) + L"개, 건너뜀 " +
        std::to_wstring(skipped) + L"개, 실패 " +
        std::to_wstring(failed) + L"개 (전체 " +
        std::to_wstring(ui.files.size()) + L"개)" + detail;
    SetStatusNote(summary.substr(0, summary.find(L'\n')));
    if (ui.label) SetWindowTextW(ui.label, summary.c_str());
    if (ui.hideBtn) ShowWindow(ui.hideBtn, SW_HIDE);
    if (ui.cancelBtn) {
        SetWindowTextW(ui.cancelBtn, L"닫기");
        EnableWindow(ui.cancelBtn, TRUE);
    }
    if (ui.dlg && !IsWindowVisible(ui.dlg))
        ShowWindow(ui.dlg, SW_SHOWNOACTIVATE);
    if (g_main) RefreshUi();
    MaybeCloseAfterJobs();
}
// Job registry for the main-window close gate + menu reopen item.
static bool AnyJobRunning() {
    return g_whisperRunning || g_subTranslating;
}
static void CancelAllJobs() {
    if (g_whisperUi) CancelWhisperUi(*g_whisperUi);
    if (g_subUi) g_subUi->job.cancel = true;
    if (g_batchUi) g_batchUi->cancel = true;
}
static void StartBatchTranslateFiles(HWND owner) {
    auto picked = OpenFilesDialog(true, true);
    std::vector<std::wstring> files;
    for (auto& f : picked) {
        if (!IsSubtitleFile(f)) continue;
        if (std::find(files.begin(), files.end(), f) == files.end())
            files.push_back(f);
    }
    if (files.empty()) {
        if (!picked.empty())
            SetStatusNote(L"자막 파일(.smi/.srt/.ass/.ssa/.vtt)만 골라주세요.");
        return;
    }
    StartBatchTranslate(owner, files);
}
static void StartBatchTranslateFolder(HWND owner) {
    BROWSEINFOW bi{};
    bi.hwndOwner = owner ? owner : g_main;
    bi.lpszTitle =
        L"자막 일괄 번역 — 폴더 안 자막 파일을 전부 번역합니다 (하위 폴더 포함)";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t path[MAX_PATH] = {};
    bool ok = SHGetPathFromIDListW(pidl, path) != FALSE;
    CoTaskMemFree(pidl);
    if (!ok || !path[0]) return;
    auto files = CollectSubtitleFiles(path);
    if (files.empty()) {
        std::wstring msg =
            L"폴더에 자막 파일(.smi/.srt/.ass/.ssa/.vtt)이 없습니다: " +
            std::wstring(path);
        SetStatusNote(msg);
        return;
    }
    StartBatchTranslate(owner, files);
}

// ---------- menus (PotPlayer-style submenus, stage 2) ----------
// Right-click menu: 열기/재생/영상/소리/자막/재생목록/설정/정보/종료.
// Every item is wired to a real action; check marks show the current
// state and menu changes write through to the same settings the
// settings dialog edits (SaveSettings), so the two never disagree.
static bool HasFileNow() {
    std::lock_guard<std::mutex> lk(g_st.mu);
    return g_st.hasFile;
}
static void SetStatusNote(const std::wstring& note) {
    g_statusNote = note;
    g_statusNoteMs = NowMs();
    if (g_main) RefreshUi();
}
static void ToggleMute() {
    g_set.muted = !g_set.muted;
    SaveSettings();
    ApplyVolume();
    if (g_main) RefreshUi();
}
// 정지: pause, back to the start, Chrome audio too. The saved resume
// position is cleared so reopening the file also starts at the top.
static void StopPlayback() {
    std::wstring file;
    bool hasFile;
    { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; hasFile = g_st.hasFile; }
    if (!hasFile) return;
    g_pendingStart = false;
    g_captionRestartDueMs = 0;
    g_eofHandled = true;  // do not let the EOF handler advance the list
    g_mpv.SetProp("pause", "yes");
    g_mpv.Cmd({"seek", "0", "absolute+exact"});
    BroadcastCmd("{\"cmd\":\"pause\"}");
    BroadcastCmd("{\"cmd\":\"seek\",\"pos\":0}");
    ClearResumePos(file);
    g_set.lastPos = 0;
    SaveSettings();
    SetStatusNote(L"정지");
}
// 화면 캡처: current frame as PNG via mpv screenshot-to-file.
// "subtitles" includes the embedded subtitle; if that fails (no VO,
// e.g. selftest vo=null) retry with the raw video frame.
static std::wstring g_lastCaptureDir;
static bool CaptureScreenshotTo(const std::wstring& dir, std::wstring& outPath,
                                int mode = 0) {  // 0 자막 포함, 1 영상만 원본
    if (!HasFileNow() || !g_mpv.h) return false;
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t name[128];
    swprintf(name, 128, L"EasyPlayer_%04d%02d%02d_%02d%02d%02d.png",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring path = dir + L"\\" + name;
    for (int i = 2; FileExists(path) && i < 100; i++) {
        wchar_t alt[160];
        swprintf(alt, 160, L"EasyPlayer_%04d%02d%02d_%02d%02d%02d_%d.png",
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                 st.wSecond, i);
        path = dir + L"\\" + alt;
    }
    auto tryShot = [&](const char* flags) {
        int r = g_mpv.CmdRet({"screenshot-to-file", WideToUtf8(path), flags});
        if (r < 0) return false;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard,
                                    &fad) &&
               (fad.nFileSizeHigh > 0 || fad.nFileSizeLow > 0);
    };
    bool ok = mode == 1 ? tryShot("video")
                        : (tryShot("subtitles") || tryShot("video"));
    if (ok) {
        outPath = path;
        g_lastCaptureDir = dir;
        return true;
    }
    DeleteFileW(path.c_str());
    return false;
}
static std::wstring PicturesDir() {
    wchar_t pics[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_MYPICTURES, nullptr, 0,
                                   pics)) &&
        pics[0])
        return pics;
    return L"";
}
static void CaptureScreenshot(int mode = 0) {
    std::wstring dir = PicturesDir();
    std::wstring file;
    { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; }
    std::wstring out;
    if ((!dir.empty() && CaptureScreenshotTo(dir, out, mode)) ||
        (!file.empty() && CaptureScreenshotTo(DirName(file), out, mode))) {
        SetStatusNote(std::wstring(mode == 1 ? L"영상만 원본 크기 캡처 저장: "
                                             : L"화면 캡처 저장: ") + out);
    } else {
        SetStatusNote(L"화면 캡처 실패 (저장할 영상 프레임이 없습니다)");
    }
}
static void OpenCaptureFolder() {
    std::wstring dir = !g_lastCaptureDir.empty() ? g_lastCaptureDir
                                                  : PicturesDir();
    if (dir.empty() ||
        (INT_PTR)ShellExecuteW(g_main, L"open", dir.c_str(), nullptr,
                               nullptr, SW_SHOWNORMAL) <= 32)
        SetStatusNote(L"캡처 폴더를 열지 못했습니다: " + dir);
    else
        SetStatusNote(L"캡처 폴더 열기: " + dir);
}
static void OpenFolderDialog(bool recursive = false) {
    BROWSEINFOW bi{};
    bi.hwndOwner = g_main;
    bi.lpszTitle = recursive
        ? L"폴더 열기 (하위 폴더 포함) — 미디어 파일을 재생목록에 넣고 첫 파일을 재생합니다"
        : L"폴더 열기 — 폴더 안 미디어 파일을 재생목록에 넣고 첫 파일을 재생합니다";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t path[MAX_PATH] = {};
    bool ok = SHGetPathFromIDListW(pidl, path) != FALSE;
    CoTaskMemFree(pidl);
    if (!ok || !path[0]) return;
    auto files = recursive ? CollectFolderMediaRecursive(path)
                           : CollectFolderMedia(path);
    if (files.empty()) {
        SetStatusNote(L"폴더에 미디어 파일이 없습니다: " + std::wstring(path));
        return;
    }
    LoadFiles(files);
}

static void SavePlaylistDialog() {
    if (g_playlist.empty()) {
        SetStatusNote(L"저장할 재생목록이 비어 있습니다");
        return;
    }
    wchar_t buf[MAX_PATH] = L"EasyPlayer 재생목록.m3u8";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = L"재생목록 (*.m3u8)\0*.m3u8\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"m3u8";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&ofn)) return;
    if (SavePlaylistTo(buf))
        SetStatusNote(L"재생목록 저장: " + std::wstring(buf) + L" (" +
                      std::to_wstring(g_playlist.size()) + L"개)");
    else
        SetStatusNote(L"재생목록 저장 실패: " + std::wstring(buf));
}
static void LoadPlaylistDialog() {
    wchar_t buf[MAX_PATH] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = L"재생목록 (*.m3u8;*.m3u)\0*.m3u8;*.m3u\0모든 파일\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return;
    LoadFiles({buf});
}
static void ToggleAlwaysOnTop() {
    g_set.alwaysOnTop = !g_set.alwaysOnTop;
    SaveSettings();
    if (g_main && !g_fullscreen)
        SetWindowPos(g_main,
                     g_set.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST,
                     0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetStatusNote(g_set.alwaysOnTop ? L"항상 위에 켜짐 (T 키)"
                                    : L"항상 위에 꺼짐 (T 키)");
}
static void ResizeWindowToVideo(int mode) {  // 0 원본 1 50% 2 화면 맞춤
    if (!g_main || g_fullscreen) return;
    int vw = (int)g_mpv.GetDouble("width", 0);
    int vh = (int)g_mpv.GetDouble("height", 0);
    if (vw <= 0 || vh <= 0) {
        SetStatusNote(L"영상 크기를 알 수 없습니다 (음악 파일이거나 파일 없음)");
        return;
    }
    HMONITOR mon = MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    int workW = mi.rcWork.right - mi.rcWork.left;
    int workH = mi.rcWork.bottom - mi.rcWork.top;
    double scale = mode == 1 ? 0.5 : 1.0;
    if (mode == 2)
        scale = std::min((double)workW / vw,
                         (double)(workH - 88) / vh);
    // Even 원본/50% must fit the work area.
    scale = std::min(scale, std::min((double)workW / vw,
                                     (double)(workH - 88) / vh));
    int clientW = std::max(480, (int)(vw * scale));
    int clientH = std::max(320, (int)(vh * scale)) + 88;
    RECT rc{0, 0, clientW, clientH};
    DWORD style = (DWORD)GetWindowLongPtrW(g_main, GWL_STYLE);
    DWORD ex = (DWORD)GetWindowLongPtrW(g_main, GWL_EXSTYLE);
    AdjustWindowRectEx(&rc, style, FALSE, ex);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    RECT wr;
    GetWindowRect(g_main, &wr);
    int x = std::clamp((int)wr.left, (int)mi.rcWork.left,
                       std::max((int)mi.rcWork.left,
                                (int)mi.rcWork.right - w));
    int y = std::clamp((int)wr.top, (int)mi.rcWork.top,
                       std::max((int)mi.rcWork.top,
                                (int)mi.rcWork.bottom - h));
    SetWindowPos(g_main, nullptr, x, y, w, h,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    SetStatusNote(mode == 0 ? L"창 크기: 영상 원본 크기"
                            : (mode == 1 ? L"창 크기: 영상 50%"
                                         : L"창 크기: 화면에 맞춤"));
}
static HMENU BuildSpeedMenu() {
    HMENU m = CreatePopupMenu();
    for (int i = 0; i < kRateCount; i++) {
        wchar_t label[32];
        swprintf(label, 32, L"%.2gx", kRates[i]);
        UINT flags = MF_STRING | (std::fabs(g_rate - kRates[i]) < 0.001 ? MF_CHECKED : 0);
        AppendMenuW(m, flags, ID_SPEED_BASE + i, label);
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    wchar_t cur[64];
    swprintf(cur, 64, L"현재 %.2gx", g_rate);
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, cur);
    AppendMenuW(m, MF_STRING, ID_MENU_SPEED_DOWN, L"0.1 느리게\t[");
    AppendMenuW(m, MF_STRING, ID_MENU_SPEED_UP, L"0.1 빠르게\t]");
    AppendMenuW(m, MF_STRING, ID_MENU_SPEED_RESET, L"1.0x로 되돌리기");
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

static HMENU BuildBatchMenu() {
    HMENU m = CreatePopupMenu();
    UINT flags = MF_STRING |
                 ((g_subTranslating || g_whisperRunning) ? MF_GRAYED : 0);
    AppendMenuW(m, flags, ID_MENU_BATCH_FILES,
                L"자막 파일 여러 개 선택…");
    AppendMenuW(m, flags, ID_MENU_BATCH_FOLDER,
                L"폴더 골라서 전부 번역… (하위 폴더 포함)");
    return m;
}
static HMENU BuildSubSaveMenu() {
    HMENU m = CreatePopupMenu();
    wchar_t delayNote[96];
    swprintf(delayNote, 96, L"지연 %+.2f초 적용", g_set.subDelayMs / 1000.0);
    AppendMenuW(m, MF_STRING, ID_MENU_SUB_SAVE_SMI,
                (std::wstring(L"SMI로 저장 (") + delayNote + L")").c_str());
    AppendMenuW(m, MF_STRING, ID_MENU_SUB_SAVE_SRT,
                (std::wstring(L"SRT로 저장 (") + delayNote + L")").c_str());
    AppendMenuW(m, MF_STRING, ID_MENU_SUB_SAVE_AS,
                L"다른 이름으로 저장… (SMI/SRT 선택)");
    return m;
}
// Shared 자막 도구 items for the CC menu and the right-click 자막 menu:
// 자막 편집기, file open (탐색기), folder in Explorer, translate,
// batch translate, 영상 자막 추출 (single item, v2.0.26), 수정된
// 자막 저장 (submenu). v2.0.28 (user correction: "자막편집기는
// 자막항목 안에 있어야지"): the editor lives INSIDE the 자막
// submenu / CC (자막) menu, never as a top-level context item.
static void AppendSubtitleTools(HMENU m) {
    AppendMenuW(m, MF_STRING, ID_MENU_SUB_EDIT, L"자막 편집기…");
    // While extraction runs, the single 영상 자막 추출 item below
    // reopens its window, so only translation needs this item.
    if (g_subTranslating) {
        AppendMenuW(m, MF_STRING, ID_MENU_PROGRESS_SHOW,
                    L"번역 진행 창 다시 열기 (번역 중…)");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(m, MF_STRING | (HasFileNow() ? 0 : MF_GRAYED),
                ID_MENU_SUB_FILE, L"자막 파일 열기 (탐색기)…");
    AppendMenuW(m, MF_STRING | (HasFileNow() ? 0 : MF_GRAYED),
                ID_MENU_SUB_EXPLORER, L"자막 폴더 탐색기로 열기");
    {
        std::wstring label;
        bool enabled = false;
        SubTranslateMenuState(label, enabled);
        AppendMenuW(m, MF_STRING | (enabled ? 0 : MF_GRAYED),
                    ID_MENU_SUB_TRANSLATE, label.c_str());
    }
    {
        std::wstring label = L"자막 " +
            LangLabelForTarget(g_set.translateLang) + L"로 일괄 번역";
        if (g_subTranslating) label += L" (번역 중…)";
        AppendMenuW(m,
                    MF_POPUP |
                        ((g_subTranslating || g_whisperRunning)
                             ? MF_GRAYED
                             : 0),
                    (UINT_PTR)BuildBatchMenu(), label.c_str());
    }
    {
        // One entry only (v2.0.26): opens the extraction window
        // with the playing file preselected; file change, model,
        // language, device, format and start all live there.
        std::wstring label;
        bool enabled = false;
        WhisperMenuState(label, enabled);
        AppendMenuW(m, MF_STRING | (enabled ? 0 : MF_GRAYED),
                    ID_MENU_WHISPER, label.c_str());
    }
    {
        std::wstring label;
        bool enabled = false;
        SubSaveMenuState(label, enabled);
        AppendMenuW(m, MF_POPUP | (enabled ? 0 : MF_GRAYED),
                    (UINT_PTR)BuildSubSaveMenu(), label.c_str());
    }
}
// CC button menu (main bar): embedded subtitle on/off + tracks + file.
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
    AppendSubtitleTools(m);  // 자막 편집기 inside the CC/자막 menu
    return m;
}
static HMENU BuildRecentMenu() {
    HMENU m = CreatePopupMenu();
    if (!g_set.recentOn) {
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0,
                    L"최근 파일 기록 꺼짐 (설정 > 일반)");
    } else if (g_set.recent.empty()) {
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"최근 파일 없음");
    } else {
        for (size_t i = 0; i < g_set.recent.size() && i < 20; i++) {
            bool exists = FileExists(g_set.recent[i]);
            std::wstring label = BaseName(g_set.recent[i]) + L"  (" +
                                 DirName(g_set.recent[i]) + L")";
            if (!exists) label += L" (없음)";
            AppendMenuW(m, MF_STRING | (exists ? 0 : MF_GRAYED),
                        ID_RECENT_BASE + (int)i, label.c_str());
        }
    }
    return m;
}
static std::wstring CurrentFilePath() {
    std::lock_guard<std::mutex> lk(g_st.mu);
    return g_st.hasFile ? g_st.file : std::wstring();
}
static void ToggleMiniMode() {
    if (g_fullscreen) return;
    // Mini toggle changes the video-area height by the bar
    // height; cover it like the other transitions (v2.0.35).
    // (Fullscreen bar auto-hide does not resize the area --
    // the bar overlays the video -- so it needs no cover.)
    {
        RECT client{};
        GetClientRect(g_main, &client);
        int areaH = client.bottom - (!g_miniMode ? 0 : BarH());
        if (client.right > 0 && areaH > 0)
            ActivateRestoreOverlay(client.right, areaH);
    }
    g_miniMode = !g_miniMode;
    g_miniBarShown = false;
    Layout();
    SetStatusNote(g_miniMode
        ? L"미니 모드: 아래쪽에 마우스를 대면 바가 나타납니다 (Esc로 끄기)"
        : L"미니 모드 끔");
}
// A-B 구간 클립 저장 (v2.0.20): re-encode the A-B range to MP4 next
// to the media file (never overwrites). Runs on a worker thread;
// completion is a status note, playback is never blocked.
static bool ExportClipSync(const std::wstring& file, double a, double b,
                           const std::wstring& out) {
    std::wstring ffmpeg = ExeDir() + L"\\ffmpeg.exe";
    if (!FileExists(ffmpeg)) ffmpeg = L"ffmpeg.exe";
    wchar_t ab[64], bb[64];
    swprintf(ab, 64, L"%.3f", a);
    swprintf(bb, 64, L"%.3f", b);
    std::wstring cmd = L"\"" + ffmpeg +
        L"\" -hide_banner -loglevel error -nostdin -ss " + ab +
        L" -to " + bb + L" -i \"" + file +
        L"\" -c:v libx264 -preset veryfast -crf 18 -c:a aac -b:a 192k"
        L" -movflags +faststart -y \"" + out + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    si.hStdOutput = nul;
    si.hStdError = nul;
    si.hStdInput = nul;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    BOOL ok = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                             nullptr, nullptr, &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) return false;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0 && FileExists(out);
}
static std::wstring ClipOutputPath(const std::wstring& file, double a,
                                   double b) {
    auto stamp = [](double t) {
        int sec = (int)t;
        wchar_t buf[32];
        swprintf(buf, 32, L"%d%02d%02d", sec / 3600, (sec / 60) % 60,
                 sec % 60);
        return std::wstring(buf);
    };
    std::wstring base = DirName(file) + L"\\" + StemName(file) +
                        L"_clip_" + stamp(a) + L"-" + stamp(b);
    std::wstring out = base + L".mp4";
    for (int i = 2; FileExists(out) && i < 100; i++)
        out = base + L" (" + std::to_wstring(i) + L").mp4";
    return out;
}
static std::atomic<bool> g_clipRunning{false};
static void StartClipSave() {
    std::wstring file = CurrentFilePath();
    if (file.empty() || IsUrlPath(file) || g_abA < 0 || g_abB <= g_abA) {
        SetStatusNote(L"클립 저장: A-B 구간을 먼저 정해주세요 (Ctrl+1, Ctrl+2)");
        return;
    }
    if (g_clipRunning.exchange(true)) {
        SetStatusNote(L"클립 저장이 이미 진행 중입니다");
        return;
    }
    double a = g_abA, b = g_abB;
    std::wstring out = ClipOutputPath(file, a, b);
    SetStatusNote(L"클립 저장 중… " + BaseName(out));
    std::thread([file, a, b, out]() {
        bool ok = ExportClipSync(file, a, b, out);
        g_clipRunning = false;
        if (g_main) {
            auto* note = new std::wstring(
                ok ? L"클립 저장 완료: " + BaseName(out)
                   : L"클립 저장 실패: " + BaseName(out));
            PostMessageW(g_main, WM_APP_CLIP_DONE, 0, (LPARAM)note);
        }
    }).detach();
}
// URL 열기 (v2.0.20): modeless input window, clipboard URL prefilled.
static HWND g_urlWin = nullptr;
static LRESULT CALLBACK UrlProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    EP_DLG_CTLCOLOR_CASES
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == 1 || id == IDOK) {
            wchar_t buf[4096];
            GetWindowTextW(GetDlgItem(hwnd, 3), buf, 4096);
            std::wstring url = buf;
            while (!url.empty() && iswspace(url.front())) url.erase(0, 1);
            while (!url.empty() && iswspace(url.back())) url.pop_back();
            if (IsUrlPath(url)) {
                DestroyWindow(hwnd);
                LoadFiles({url});
                if (g_main) SetForegroundWindow(g_main);
            } else {
                SetWindowTextW(GetDlgItem(hwnd, 4),
                               L"http:// 또는 https:// 로 시작하는 주소를 입력해주세요");
            }
            return 0;
        }
        if (id == 2 || id == IDCANCEL) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (g_urlWin == hwnd) g_urlWin = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void OpenUrlDialog() {
    if (g_urlWin && IsWindow(g_urlWin)) {
        ShowWindow(g_urlWin, SW_RESTORE);
        SetForegroundWindow(g_urlWin);
        return;
    }
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = UrlProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"EasyPlayerUrl";
        wc.hbrBackground = DialogBrush();
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        registered = true;
    }
    int dpi = 96;
    // Client 560x134 (was outer 560x150, so controls were cramped
    // against the bottom edge).
    g_urlWin = CreateClientDialog(L"EasyPlayerUrl", L"URL 열기", 560, 134,
                                  g_main, GetModuleHandleW(nullptr), &dpi,
                                  WS_MINIMIZEBOX, true);
    if (!g_urlWin) return;
    auto S = [&](int v) { return DpiScale(v, dpi); };
    HFONT font = MakeDpiFont(dpi);
    auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style,
                  int cx, int cy, int cw, int ch, int id) {
        HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                                 S(cx), S(cy), S(cw), S(ch), g_urlWin,
                                 (HMENU)(INT_PTR)id,
                                 GetModuleHandleW(nullptr), nullptr);
        SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
        return c;
    };
    mk(L"STATIC", L"재생할 스트림 주소 (http/https/rtsp):", 0, 20, 16, 520,
       20, 0);
    HWND edit = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 20,
                   42, 520, 32, 3);
    mk(L"STATIC", L"", 0, 20, 88, 336, 20, 4);
    mk(L"BUTTON", L"열기", BS_DEFPUSHBUTTON | WS_TABSTOP, 364, 84, 84, 34, 1);
    mk(L"BUTTON", L"취소", BS_PUSHBUTTON | WS_TABSTOP, 456, 84, 84, 34, 2);
    // Prefill from clipboard when it holds a URL.
    if (OpenClipboard(g_urlWin)) {
        HANDLE data = GetClipboardData(CF_UNICODETEXT);
        if (data) {
            const wchar_t* text = (const wchar_t*)GlobalLock(data);
            if (text && IsUrlPath(text)) SetWindowTextW(edit, text);
            if (text) GlobalUnlock(data);
        }
        CloseClipboard();
    }
    ShowWindow(g_urlWin, SW_SHOW);
    SetForegroundWindow(g_urlWin);
    SetFocus(edit);
    SendMessageW(edit, EM_SETSEL, 0, -1);
}

static HMENU BuildOpenMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, ID_MENU_OPEN, L"파일 열기\tCtrl+O");
    AppendMenuW(m, MF_STRING, ID_MENU_OPEN_URL, L"URL 열기…\tCtrl+U");
    AppendMenuW(m, MF_STRING, ID_MENU_OPEN_FOLDER, L"폴더 열기");
    AppendMenuW(m, MF_STRING, ID_MENU_OPEN_FOLDER_REC,
                L"폴더 열기 (하위 폴더 포함)");
    AppendMenuW(m, MF_STRING, ID_MENU_PLAYLIST_LOAD,
                L"재생목록 불러오기 (.m3u8)…");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildRecentMenu(), L"최근 파일");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (HasFileNow() ? 0 : MF_GRAYED),
                ID_MENU_SUB_FILE, L"자막 파일 열기 (탐색기)…");
    return m;
}
static HMENU BuildRepeatMenu() {
    static const wchar_t* labels[] = {L"반복 없음 (목록 한 번 재생)",
                                      L"한 파일 반복", L"전체 목록 반복"};
    HMENU m = CreatePopupMenu();
    for (int i = 0; i < 3; i++)
        AppendMenuW(m, MF_STRING | (g_set.repeatMode == i ? MF_CHECKED : 0),
                    ID_REPEAT_BASE + i, labels[i]);
    return m;
}
static HMENU BuildChapterMenu() {
    HMENU m = CreatePopupMenu();
    auto chs = GetChapters();
    if (chs.empty()) {
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"챕터 없음");
        return m;
    }
    int cur = ChapterIndexAt(chs, g_mpv.GetDouble("time-pos", 0));
    AppendMenuW(m, MF_STRING, ID_MENU_CHAPTER_PREV, L"이전 챕터\tPgUp");
    AppendMenuW(m, MF_STRING, ID_MENU_CHAPTER_NEXT, L"다음 챕터\tPgDn");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    for (size_t i = 0; i < chs.size() && i < 100; i++) {
        std::wstring label = ClockText(chs[i].time) + L"  " + chs[i].title;
        AppendMenuW(m, MF_STRING | ((int)i == cur ? MF_CHECKED : 0),
                    ID_CHAPTER_BASE + (int)i, label.c_str());
    }
    return m;
}
static HMENU BuildAbMenu() {
    HMENU m = CreatePopupMenu();
    bool hasFile = HasFileNow();
    UINT f = MF_STRING | (hasFile ? 0 : MF_GRAYED);
    std::wstring a = L"A 지점 정하기\tCtrl+1";
    if (g_abA >= 0) a += L" (현재 " + ClockText(g_abA) + L")";
    std::wstring b = L"B 지점 정하고 반복 시작\tCtrl+2";
    if (g_abB >= 0) b += L" (현재 " + ClockText(g_abB) + L")";
    AppendMenuW(m, f, ID_MENU_AB_A, a.c_str());
    AppendMenuW(m, f | (g_abA < 0 ? MF_GRAYED : 0), ID_MENU_AB_B, b.c_str());
    AppendMenuW(m, MF_STRING | (g_abA < 0 ? MF_GRAYED : 0),
                ID_MENU_AB_CLEAR, L"구간 반복 해제\tCtrl+0");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING |
                       ((hasFile && g_abA >= 0 && g_abB > g_abA &&
                         !IsUrlPath(CurrentFilePath()))
                            ? 0 : MF_GRAYED),
                ID_MENU_CLIP_SAVE,
                L"A-B 구간 클립 저장 (MP4, 파일 옆에)");
    return m;
}
static HMENU BuildBookmarkMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (HasFileNow() ? 0 : MF_GRAYED),
                ID_MENU_BOOKMARK_ADD, L"현재 위치 북마크 추가\tB");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (g_set.bookmarks.empty()) {
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"북마크 없음");
    } else {
        for (size_t i = 0; i < g_set.bookmarks.size() && i < 30; i++) {
            const auto& bm = g_set.bookmarks[i];
            std::wstring label = BaseName(bm.path) + L"  " + ClockText(bm.pos);
            if (!FileExists(bm.path)) label += L" (없음)";
            AppendMenuW(m, MF_STRING | (FileExists(bm.path) ? 0 : MF_GRAYED),
                        ID_BOOKMARK_BASE + (int)i, label.c_str());
        }
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, ID_MENU_BOOKMARK_DEL_CUR,
                    L"현재 파일 북마크 삭제");
        AppendMenuW(m, MF_STRING, ID_MENU_BOOKMARK_DEL_ALL,
                    L"북마크 전부 삭제");
    }
    return m;
}
static HMENU BuildPlayMenu() {
    HMENU m = CreatePopupMenu();
    bool hasFile = HasFileNow();
    UINT fileFlags = MF_STRING | (hasFile ? 0 : MF_GRAYED);
    bool paused = !hasFile || g_mpv.GetFlag("pause", false);
    AppendMenuW(m, fileFlags, ID_MENU_PLAY,
                paused ? L"재생\tSpace" : L"일시정지\tSpace");
    AppendMenuW(m, fileFlags, ID_MENU_STOP, L"정지");
    wchar_t back[64], fwd[64];
    swprintf(back, 64, L"-%d초\t←", g_set.skipSec);
    swprintf(fwd, 64, L"+%d초\t→", g_set.skipSec);
    AppendMenuW(m, fileFlags, ID_MENU_BACK, back);
    AppendMenuW(m, fileFlags, ID_MENU_FWD, fwd);
    AppendMenuW(m, fileFlags, ID_MENU_FRAME_BACK, L"한 프레임 뒤로\t,");
    AppendMenuW(m, fileFlags, ID_MENU_FRAME_FWD, L"한 프레임 앞으로\t.");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildSpeedMenu(), L"배속");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildRepeatMenu(), L"반복");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildChapterMenu(), L"챕터");
    {
        std::wstring ab = L"구간 반복 (A-B)";
        if (g_abA >= 0 && g_abB > g_abA)
            ab += L" (" + ClockText(g_abA) + L"~" + ClockText(g_abB) + L")";
        else if (g_abA >= 0)
            ab += L" (A " + ClockText(g_abA) + L")";
        AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildAbMenu(), ab.c_str());
    }
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildBookmarkMenu(), L"북마크");
    return m;
}
static HMENU BuildAspectMenu() {
    static const wchar_t* labels[] = {L"원본 비율", L"16:9", L"4:3",
                                      L"꽉 채우기 (늘리기)"};
    HMENU m = CreatePopupMenu();
    for (int i = 0; i < 4; i++)
        AppendMenuW(m, MF_STRING | (g_set.aspectMode == i ? MF_CHECKED : 0),
                    ID_ASPECT_BASE + i, labels[i]);
    return m;
}
static HMENU BuildRotateMenu() {
    HMENU m = CreatePopupMenu();
    for (int i = 0; i < 4; i++) {
        std::wstring label = std::to_wstring(i * 90) + L"도";
        AppendMenuW(m, MF_STRING | (g_set.rotation == i * 90 ? MF_CHECKED : 0),
                    ID_ROTATE_BASE + i, label.c_str());
    }
    return m;
}
static const wchar_t* kColorPresetLabels[] = {
    L"원본", L"선명하게", L"영화", L"밝게", L"흑백"};
static const int kColorPresets[][4] = {  // 밝기/대비/채도/감마
    {0, 0, 0, 0}, {0, 15, 25, 0}, {-5, 10, -10, 5},
    {20, -5, 5, 10}, {0, 10, -100, 0}};
static int CurrentColorPreset() {
    for (int i = 0; i < 5; i++)
        if (g_set.brightness == kColorPresets[i][0] &&
            g_set.contrast == kColorPresets[i][1] &&
            g_set.saturation == kColorPresets[i][2] &&
            g_set.gamma == kColorPresets[i][3])
            return i;
    return -1;
}
static HMENU BuildVideoMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildAspectMenu(), L"화면 비율");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildRotateMenu(), L"회전");
    {
        HMENU f = CreatePopupMenu();
        AppendMenuW(f, MF_STRING | (g_set.flipH ? MF_CHECKED : 0),
                    ID_MENU_FLIP_H, L"좌우 반전");
        AppendMenuW(f, MF_STRING | (g_set.flipV ? MF_CHECKED : 0),
                    ID_MENU_FLIP_V, L"상하 반전");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)f, L"반전");
    }
    {
        HMENU c = CreatePopupMenu();
        int cur = CurrentColorPreset();
        for (int i = 0; i < 5; i++)
            AppendMenuW(c, MF_STRING | (cur == i ? MF_CHECKED : 0),
                        ID_COLOR_PRESET_BASE + i, kColorPresetLabels[i]);
        AppendMenuW(m, MF_POPUP, (UINT_PTR)c, L"색상 프리셋");
    }
    AppendMenuW(m, MF_STRING | (g_set.deinterlace ? MF_CHECKED : 0),
                ID_MENU_DEINTERLACE, L"디인터레이스");
    {
        static const wchar_t* labels[] = {
            L"자동", L"끄기 (clip)", L"부드럽게 (mobius)",
            L"영화처럼 (hable)", L"밝게 (reinhard)"};
        HMENU t = CreatePopupMenu();
        for (int i = 0; i < 5; i++)
            AppendMenuW(t, MF_STRING | (g_set.toneMapping == i ? MF_CHECKED : 0),
                        ID_TONE_BASE + i, labels[i]);
        AppendMenuW(m, MF_POPUP, (UINT_PTR)t, L"HDR 톤매핑");
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_fullscreen ? MF_CHECKED : 0),
                ID_MENU_FULL, L"전체화면\tEnter");
    AppendMenuW(m, MF_STRING | (g_miniMode ? MF_CHECKED : 0),
                ID_MENU_MINI, L"미니 모드 (아래 바 숨기기)");
    AppendMenuW(m, MF_STRING | (g_set.mouseGesture ? MF_CHECKED : 0),
                ID_MENU_GESTURE,
                L"마우스 제스처 (우클릭 드래그 ←→탐색 ↑↓볼륨)");
    AppendMenuW(m, MF_STRING | (g_set.alwaysOnTop ? MF_CHECKED : 0),
                ID_MENU_ALWAYS_TOP, L"항상 위에\tT");
    {
        HMENU ws = CreatePopupMenu();
        AppendMenuW(ws, MF_STRING, ID_MENU_WINSIZE_100, L"영상 원본 크기");
        AppendMenuW(ws, MF_STRING, ID_MENU_WINSIZE_50, L"영상 50% 크기");
        AppendMenuW(ws, MF_STRING, ID_MENU_WINSIZE_FIT, L"화면에 맞춤");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)ws, L"창 크기");
    }
    RefreshTracks();
    bool hasVideo = false;
    for (auto& t : g_tracks) if (t.type == "video") hasVideo = true;
    {
        HMENU shot = CreatePopupMenu();
        UINT f = MF_STRING | (HasFileNow() && hasVideo ? 0 : MF_GRAYED);
        AppendMenuW(shot, f, ID_MENU_SHOT_SUB, L"자막 포함 캡처 (PNG)");
        AppendMenuW(shot, f, ID_MENU_SHOT_VIDEO, L"영상만 원본 크기 캡처 (PNG)");
        AppendMenuW(shot, MF_STRING, ID_MENU_SHOT_FOLDER, L"캡처 폴더 열기");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)shot, L"화면 캡처");
    }
    return m;
}
// Sound always comes from the player (v2.0.30); Chrome only
// listens at caption-minimum volume. Which system device the
// player sound goes to is selectable (v2.0.32, user).
static std::vector<AudioDevice> g_menuAudioDevices;
static HMENU BuildAudioDeviceMenu() {
    g_menuAudioDevices = ListAudioDevicesForUi();
    HMENU m = CreatePopupMenu();
    for (size_t i = 0; i < g_menuAudioDevices.size() && i < 100; i++) {
        const AudioDevice& d = g_menuAudioDevices[i];
        std::wstring label;
        for (wchar_t ch : d.label) {  // & is a menu mnemonic
            label += ch;
            if (ch == L'&') label += L'&';
        }
        UINT flags = MF_STRING |
                     (d.name == g_set.audioDevice ? MF_CHECKED : 0) |
                     (d.missing ? MF_GRAYED : 0);
        AppendMenuW(m, flags, ID_AUDIO_DEVICE_BASE + (int)i,
                    label.c_str());
    }
    return m;
}
static HMENU BuildSoundMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (g_set.muted ? MF_CHECKED : 0),
                ID_MENU_MUTE, L"음소거\tM");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildAudioDeviceMenu(),
                L"오디오 출력장치");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildAudioMenu(), L"오디오 트랙");
    {
        HMENU d = CreatePopupMenu();
        AppendMenuW(d, MF_STRING, ID_MENU_AUDIO_DELAY_DOWN,
                    L"-100ms (소리 빠르게)\tShift+Z");
        AppendMenuW(d, MF_STRING, ID_MENU_AUDIO_DELAY_UP,
                    L"+100ms (소리 늦게)\tShift+X");
        AppendMenuW(d, MF_STRING | (g_set.audioDelayMs == 0 ? MF_CHECKED : 0),
                    ID_MENU_AUDIO_DELAY_RESET, L"초기화 (0ms)");
        wchar_t label[96];
        swprintf(label, 96, L"오디오 지연 (현재 %+dms)", g_set.audioDelayMs);
        AppendMenuW(m, MF_POPUP, (UINT_PTR)d, label);
    }
    {
        static const wchar_t* labels[] = {L"끄기", L"저음 강조", L"고음 강조",
                                          L"음성 선명", L"록"};
        HMENU e = CreatePopupMenu();
        for (int i = 0; i < 5; i++)
            AppendMenuW(e, MF_STRING | (g_set.eqPreset == i ? MF_CHECKED : 0),
                        ID_EQ_BASE + i, labels[i]);
        AppendMenuW(m, MF_POPUP, (UINT_PTR)e, L"이퀄라이저");
    }
    {
        static const wchar_t* labels[] = {L"원본 (스테레오)", L"모노로 합치기",
                                          L"좌우 바꾸기"};
        HMENU c = CreatePopupMenu();
        for (int i = 0; i < 3; i++)
            AppendMenuW(c, MF_STRING | (g_set.channelMix == i ? MF_CHECKED : 0),
                        ID_CHANNEL_BASE + i, labels[i]);
        AppendMenuW(m, MF_POPUP, (UINT_PTR)c, L"채널");
    }
    return m;
}
static HMENU BuildSubTrackMenu() {
    RefreshTracks();
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (!g_set.ccOn ? MF_CHECKED : 0),
                ID_MENU_SUB_OFF, L"끄기");
    int idx = 0;
    for (auto& t : g_tracks) {
        if (t.type != "sub") continue;
        AppendMenuW(m, MF_STRING | (t.selected && g_set.ccOn ? MF_CHECKED : 0),
                    ID_SUB_BASE + idx, TrackLabel(t).c_str());
        idx++;
    }
    if (idx == 0) {
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"내장 자막 트랙 없음");
    }
    return m;
}
static HMENU BuildSubDelayMenu() {
    static const wchar_t* labels[] = {L"-1초", L"-0.5초", L"-0.1초",
                                      L"초기화 (0초)", L"+0.1초", L"+0.5초",
                                      L"+1초"};
    HMENU m = CreatePopupMenu();
    for (int i = 0; i < 7; i++) {
        UINT flags = MF_STRING |
            (kSubDelaySteps[i] == 0 && g_set.subDelayMs == 0 ? MF_CHECKED : 0);
        AppendMenuW(m, flags, ID_SUBDELAY_BASE + i, labels[i]);
    }
    return m;
}
static HMENU BuildCaptionMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (g_set.ccOn ? MF_CHECKED : 0),
                ID_MENU_CC_TOGGLE, L"내장 자막 켜기");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildSubTrackMenu(), L"내장 자막 트랙");
    AppendSubtitleTools(m);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    // Same toggle as the main-bar 번역 button (g_set.captionOn).
    AppendMenuW(m, MF_STRING | (g_set.captionOn ? MF_CHECKED : 0),
                ID_MENU_CAPTION_TOGGLE, L"크롬 자막 켜기");
    wchar_t delayLabel[96];
    swprintf(delayLabel, 96, L"자막 지연 (현재 %+.2f초)",
             g_set.subDelayMs / 1000.0);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildSubDelayMenu(), delayLabel);
    AppendMenuW(m, MF_STRING | (HasFileNow() ? 0 : MF_GRAYED),
                ID_MENU_SUB_PREV, L"이전 대사\tShift+←");
    AppendMenuW(m, MF_STRING | (HasFileNow() ? 0 : MF_GRAYED),
                ID_MENU_SUB_NEXT, L"다음 대사\tShift+→");
    {
        // 이중 자막: 보조 트랙을 주 자막과 함께 표시 (mpv secondary-sid)
        RefreshTracks();
        HMENU sec = CreatePopupMenu();
        std::string curSec = g_mpv.GetString("secondary-sid");
        AppendMenuW(sec, MF_STRING |
                             ((curSec.empty() || curSec == "no")
                                  ? MF_CHECKED : 0),
                    ID_MENU_SECONDARY_OFF, L"끄기");
        int idx = 0;
        for (auto& t : g_tracks) {
            if (t.type != "sub") continue;
            AppendMenuW(sec, MF_STRING |
                                 (curSec == std::to_string(t.id)
                                      ? MF_CHECKED : 0),
                        ID_SECONDARY_BASE + idx, TrackLabel(t).c_str());
            idx++;
        }
        if (idx == 0)
            AppendMenuW(sec, MF_STRING | MF_GRAYED, 0, L"내장 자막 트랙 없음");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)sec, L"이중 자막 (보조 자막)");
    }
    {
        static const wchar_t* labels[] = {
            L"기본 (흰색·보통 크기)", L"크게·노란색", L"작게",
            L"위쪽에 표시"};
        HMENU st = CreatePopupMenu();
        for (int i = 0; i < 4; i++)
            AppendMenuW(st, MF_STRING, ID_SUBSTYLE_BASE + i, labels[i]);
        AppendMenuW(m, MF_POPUP, (UINT_PTR)st, L"자막 스타일 프리셋");
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_MENU_CAPTION, L"크롬 자막 설정 열기");
    return m;
}
static HMENU BuildSkinMenu() {
    HMENU m = CreatePopupMenu();
    int cur = ThemeIndexFromName(g_set.theme);
    for (int i = 0; i < kThemeCount; i++)
        AppendMenuW(m, MF_STRING | (cur == i ? MF_CHECKED : 0),
                    ID_THEME_BASE + i, kThemes[i].label);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    HMENU icons = CreatePopupMenu();
    int curSet = IconSetIndexFromName(g_set.iconSet);
    for (int i = 0; i < kIconSetCount; i++)
        AppendMenuW(icons, MF_STRING | (curSet == i ? MF_CHECKED : 0),
                    ID_ICONSET_BASE + i, kIconSets[i].label);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)icons, L"아이콘 세트");
    return m;
}
static HMENU BuildPlaylistMenu() {
    HMENU m = CreatePopupMenu();
    bool open = g_playlistWnd && IsWindowVisible(g_playlistWnd);
    AppendMenuW(m, MF_STRING | (open ? MF_CHECKED : 0),
                ID_MENU_PLAYLIST, L"목록 창 열기/닫기");
    std::wstring info = g_playlist.empty()
        ? L"재생목록 비어 있음"
        : L"재생목록 " + std::to_wstring(g_playlist.size()) + L"개";
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, info.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    {
        HMENU sort = CreatePopupMenu();
        UINT f = MF_STRING | (g_playlist.size() < 2 ? MF_GRAYED : 0);
        AppendMenuW(sort, f, ID_MENU_SORT_ASC, L"이름순 (ep2 < ep10)");
        AppendMenuW(sort, f, ID_MENU_SORT_DESC, L"이름 역순");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)sort, L"정렬");
    }
    AppendMenuW(m, MF_STRING | (g_set.shuffle ? MF_CHECKED : 0),
                ID_MENU_SHUFFLE, L"섞기 (끝나면 무작위 다음)");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_playlist.empty() ? MF_GRAYED : 0),
                ID_MENU_PLAYLIST_SAVE, L"재생목록 저장 (.m3u8)…");
    AppendMenuW(m, MF_STRING, ID_MENU_PLAYLIST_LOAD,
                L"재생목록 불러오기 (.m3u8)…");
    return m;
}
static HMENU BuildContextMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildOpenMenu(), L"열기");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildPlayMenu(), L"재생");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildVideoMenu(), L"영상");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildSoundMenu(), L"소리");
    // 자막 편집기 is inside the 자막 submenu (v2.0.28), not top-level.
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildCaptionMenu(), L"자막");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildPlaylistMenu(), L"재생목록");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)BuildSkinMenu(), L"스킨");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_MENU_FILE_INFO, L"파일 정보");
    // No separate 단축키 menu/window (v2.0.28): 단축키 목록/바꾸기는
    // 설정창 단축키 탭 (F1 opens it).
    AppendMenuW(m, MF_STRING, ID_MENU_SETTINGS, L"설정…\tF1");
    AppendMenuW(m, MF_STRING, ID_MENU_INFO, L"정보");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_MENU_EXIT, L"종료");
    return m;
}
static void HandleMenuCommand(int id) {
    if (id >= ID_SPEED_BASE && id < ID_SPEED_BASE + kRateCount) {
        SetRate(kRates[id - ID_SPEED_BASE]);
        if (g_main) RefreshUi();
        return;
    }
    if (id >= ID_AUDIO_DEVICE_BASE && id < ID_AUDIO_DEVICE_BASE + 100) {
        int idx = id - ID_AUDIO_DEVICE_BASE;
        if (idx < (int)g_menuAudioDevices.size() &&
            !g_menuAudioDevices[idx].missing)
            SelectAudioDevice(g_menuAudioDevices[idx]);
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
    if (id >= ID_RECENT_BASE && id < ID_RECENT_BASE + 20) {
        int idx = id - ID_RECENT_BASE;
        if (idx < (int)g_set.recent.size() &&
            (FileExists(g_set.recent[idx]) || IsUrlPath(g_set.recent[idx])))
            LoadFiles({g_set.recent[idx]});
        return;
    }
    if (id >= ID_REPEAT_BASE && id < ID_REPEAT_BASE + 3) {
        g_set.repeatMode = id - ID_REPEAT_BASE;
        SaveSettings();
        return;
    }
    if (id >= ID_ASPECT_BASE && id < ID_ASPECT_BASE + 4) {
        g_set.aspectMode = id - ID_ASPECT_BASE;
        SaveSettings();
        ApplyMpvSettings();
        return;
    }
    if (id >= ID_ROTATE_BASE && id < ID_ROTATE_BASE + 4) {
        g_set.rotation = (id - ID_ROTATE_BASE) * 90;
        SaveSettings();
        ApplyMpvSettings();
        return;
    }
    if (id >= ID_THEME_BASE && id < ID_THEME_BASE + kThemeCount) {
        int idx = id - ID_THEME_BASE;
        g_set.theme = kThemes[idx].id;
        SaveSettings();          // menu choice applies + saves at once
        ApplyTheme(idx);
        SetStatusNote(std::wstring(L"스킨: ") + kThemes[idx].label);
        return;
    }
    if (id >= ID_ICONSET_BASE && id < ID_ICONSET_BASE + kIconSetCount) {
        int idx = id - ID_ICONSET_BASE;
        g_set.iconSet = kIconSets[idx].id;
        SaveSettings();          // menu choice applies + saves at once
        ApplyIconSet(idx);
        SetStatusNote(std::wstring(L"아이콘 세트: ") +
                      kIconSets[idx].label);
        return;
    }
    if (id >= ID_CHAPTER_BASE && id < ID_CHAPTER_BASE + 100) {
        GoChapter(id - ID_CHAPTER_BASE);
        return;
    }
    if (id >= ID_EQ_BASE && id < ID_EQ_BASE + 5) {
        g_set.eqPreset = id - ID_EQ_BASE;
        SaveSettings();
        ApplyMpvSettings();
        if (HasFileNow())
            SendLoadCmd(g_mpv.GetDouble("time-pos", 0),
                        !g_mpv.GetFlag("pause", false));
        static const wchar_t* labels[] = {L"끄기", L"저음 강조", L"고음 강조",
                                          L"음성 선명", L"록"};
        SetStatusNote(std::wstring(L"이퀄라이저: ") + labels[g_set.eqPreset]);
        return;
    }
    if (id >= ID_CHANNEL_BASE && id < ID_CHANNEL_BASE + 3) {
        g_set.channelMix = id - ID_CHANNEL_BASE;
        SaveSettings();
        ApplyMpvSettings();
        if (HasFileNow())
            SendLoadCmd(g_mpv.GetDouble("time-pos", 0),
                        !g_mpv.GetFlag("pause", false));
        static const wchar_t* labels[] = {L"원본 (스테레오)",
                                          L"모노로 합치기", L"좌우 바꾸기"};
        SetStatusNote(std::wstring(L"채널: ") + labels[g_set.channelMix]);
        return;
    }
    if (id >= ID_TONE_BASE && id < ID_TONE_BASE + 5) {
        g_set.toneMapping = id - ID_TONE_BASE;
        SaveSettings();
        ApplyMpvSettings();
        SetStatusNote(L"HDR 톤매핑 변경 (HDR 영상에서 차이 확인)");
        return;
    }
    if (id >= ID_COLOR_PRESET_BASE && id < ID_COLOR_PRESET_BASE + 5) {
        int i = id - ID_COLOR_PRESET_BASE;
        g_set.brightness = kColorPresets[i][0];
        g_set.contrast = kColorPresets[i][1];
        g_set.saturation = kColorPresets[i][2];
        g_set.gamma = kColorPresets[i][3];
        SaveSettings();
        ApplyMpvSettings();
        SetStatusNote(std::wstring(L"색상 프리셋: ") +
                      kColorPresetLabels[i]);
        return;
    }
    if (id >= ID_SUBSTYLE_BASE && id < ID_SUBSTYLE_BASE + 4) {
        // 크기/색/위치 프리셋 (설정 자막 탭과 같은 값)
        static const int presets[][3] = {  // 크기/색/위치
            {55, 0, 100}, {75, 1, 100}, {40, 0, 100}, {55, 0, 75}};
        int i = id - ID_SUBSTYLE_BASE;
        g_set.subFontSize = presets[i][0];
        g_set.subColor = presets[i][1];
        g_set.subPos = presets[i][2];
        SaveSettings();
        ApplyMpvSettings();
        SetStatusNote(L"자막 스타일 프리셋 적용");
        return;
    }
    if (id >= ID_SECONDARY_BASE && id < ID_SECONDARY_BASE + 100) {
        int want = id - ID_SECONDARY_BASE, idx = 0;
        for (auto& t : g_tracks) {
            if (t.type != "sub") continue;
            if (idx++ == want) {
                g_set.ccOn = true;
                SaveSettings();
                g_mpv.SetProp("secondary-sid", std::to_string(t.id));
                g_mpv.SetProp("secondary-sub-visibility", "yes");
                SetStatusNote(L"이중 자막: " + TrackLabel(t));
                return;
            }
        }
        return;
    }
    if (id >= ID_BOOKMARK_BASE && id < ID_BOOKMARK_BASE + 30) {
        GoBookmark(id - ID_BOOKMARK_BASE);
        return;
    }
    if (id >= ID_SUBDELAY_BASE && id < ID_SUBDELAY_BASE + 7) {
        int step = kSubDelaySteps[id - ID_SUBDELAY_BASE];
        SetSubDelayMs(step == 0 ? 0 : g_set.subDelayMs + step);
        wchar_t note[96];
        swprintf(note, 96, L"자막 지연 %+.2f초", g_set.subDelayMs / 1000.0);
        SetStatusNote(note);
        return;
    }
    switch (id) {
    case ID_MENU_OPEN: OpenDialog(); break;
    case ID_MENU_OPEN_FOLDER: OpenFolderDialog(); break;
    case ID_MENU_OPEN_FOLDER_REC: OpenFolderDialog(true); break;
    case ID_MENU_PLAYLIST_SAVE: SavePlaylistDialog(); break;
    case ID_MENU_PLAYLIST_LOAD: LoadPlaylistDialog(); break;
    case ID_MENU_SORT_ASC:
        if (SortPlaylist(false)) SetStatusNote(L"재생목록 이름순 정렬");
        break;
    case ID_MENU_SORT_DESC:
        if (SortPlaylist(true)) SetStatusNote(L"재생목록 이름 역순 정렬");
        break;
    case ID_MENU_SHUFFLE:
        g_set.shuffle = !g_set.shuffle;
        SaveSettings();
        SetStatusNote(g_set.shuffle ? L"섞기 켜짐 (끝나면 무작위 다음)"
                                    : L"섞기 꺼짐");
        break;
    case ID_MENU_ALWAYS_TOP: ToggleAlwaysOnTop(); break;
    case ID_MENU_WINSIZE_100: ResizeWindowToVideo(0); break;
    case ID_MENU_WINSIZE_50: ResizeWindowToVideo(1); break;
    case ID_MENU_WINSIZE_FIT: ResizeWindowToVideo(2); break;
    case ID_MENU_CC_TOGGLE: ToggleCc(); break;
    case ID_MENU_SUB_OFF:
        if (g_set.ccOn) ToggleCc();
        break;
    case ID_MENU_SUB_FILE: OpenSubtitleDialog(); break;
    case ID_MENU_SUB_EXPLORER: OpenSubtitleFolderInExplorer(); break;
    case ID_MENU_SUB_TRANSLATE: StartSubtitleTranslation(g_main); break;
    case ID_MENU_BATCH_FILES: StartBatchTranslateFiles(g_main); break;
    case ID_MENU_BATCH_FOLDER: StartBatchTranslateFolder(g_main); break;
    case ID_MENU_WHISPER: OpenWhisperWindow(g_main); break;
    case ID_MENU_PROGRESS_SHOW: ShowProgressWindow(); break;
    case ID_MENU_SUB_SAVE_SMI: SaveEditedSubtitle(g_main, "smi"); break;
    case ID_MENU_SUB_SAVE_SRT: SaveEditedSubtitle(g_main, "srt"); break;
    case ID_MENU_SUB_SAVE_AS: SaveEditedSubtitle(g_main, ""); break;
    case ID_MENU_SUB_EDIT: OpenSubtitleEditor(g_main); break;
    case ID_MENU_PLAY: TogglePlay(); break;
    case ID_MENU_STOP: StopPlayback(); break;
    case ID_MENU_BACK: SeekRel(-g_set.skipSec); break;
    case ID_MENU_FWD: SeekRel(g_set.skipSec); break;
    case ID_MENU_SCREENSHOT: CaptureScreenshot(0); break;
    case ID_MENU_MUTE: ToggleMute(); break;
    case ID_MENU_PLAYLIST: TogglePlaylistWindow(); break;
    case ID_MENU_FULL: SetFullscreen(!g_fullscreen); break;
    case ID_MENU_SETTINGS: OpenSettingsDialog(); break;
    case ID_MENU_INFO: OpenSettingsDialog(10); break;  // 정보 tab
    case ID_MENU_EXIT:
        if (g_main) PostMessageW(g_main, WM_CLOSE, 0, 0);
        break;
    case ID_MENU_CAPTION:
        OpenCaptionSettingsUi(nullptr);
        break;
    case ID_MENU_CAPTION_TOGGLE:
        ToggleChromeCaption();
        break;
    case ID_MENU_AB_A: SetAbPoint(false); break;
    case ID_MENU_AB_B: SetAbPoint(true); break;
    case ID_MENU_AB_CLEAR: ClearAbLoop(); break;
    case ID_MENU_OPEN_URL: OpenUrlDialog(); break;
    case ID_MENU_MINI: ToggleMiniMode(); break;
    case ID_MENU_CLIP_SAVE: StartClipSave(); break;
    case ID_MENU_GESTURE:
        g_set.mouseGesture = !g_set.mouseGesture;
        SaveSettings();
        break;
    case ID_MENU_FRAME_BACK: FrameStep(-1); break;
    case ID_MENU_FRAME_FWD: FrameStep(1); break;
    case ID_MENU_SPEED_DOWN: AdjustRate(-0.1); break;
    case ID_MENU_SPEED_UP: AdjustRate(0.1); break;
    case ID_MENU_SPEED_RESET: AdjustRate(1.0 - g_rate); break;
    case ID_MENU_CHAPTER_PREV: GoChapterRel(-1); break;
    case ID_MENU_CHAPTER_NEXT: GoChapterRel(1); break;
    case ID_MENU_BOOKMARK_ADD: AddBookmark(); break;
    case ID_MENU_BOOKMARK_DEL_CUR: DeleteCurrentFileBookmarks(); break;
    case ID_MENU_BOOKMARK_DEL_ALL:
        g_set.bookmarks.clear();
        SaveSettings();
        SetStatusNote(L"북마크 전부 삭제");
        break;
    case ID_MENU_SUB_PREV: SubSeekLine(-1); break;
    case ID_MENU_SUB_NEXT: SubSeekLine(1); break;
    case ID_MENU_AUDIO_DELAY_DOWN: AdjustAudioDelay(-100); break;
    case ID_MENU_AUDIO_DELAY_UP: AdjustAudioDelay(100); break;
    case ID_MENU_AUDIO_DELAY_RESET: AdjustAudioDelay(-g_set.audioDelayMs); break;
    case ID_MENU_FLIP_H:
        g_set.flipH = !g_set.flipH;
        SaveSettings(); ApplyMpvSettings();
        SetStatusNote(g_set.flipH ? L"좌우 반전 켜짐" : L"좌우 반전 꺼짐");
        break;
    case ID_MENU_FLIP_V:
        g_set.flipV = !g_set.flipV;
        SaveSettings(); ApplyMpvSettings();
        SetStatusNote(g_set.flipV ? L"상하 반전 켜짐" : L"상하 반전 꺼짐");
        break;
    case ID_MENU_DEINTERLACE:
        g_set.deinterlace = !g_set.deinterlace;
        SaveSettings(); ApplyMpvSettings();
        SetStatusNote(g_set.deinterlace ? L"디인터레이스 켜짐"
                                        : L"디인터레이스 꺼짐");
        break;
    case ID_MENU_SHOT_SUB: CaptureScreenshot(0); break;
    case ID_MENU_SHOT_VIDEO: CaptureScreenshot(1); break;
    case ID_MENU_SHOT_FOLDER: OpenCaptureFolder(); break;
    case ID_MENU_SECONDARY_OFF:
        g_mpv.SetProp("secondary-sid", "no");
        SetStatusNote(L"이중 자막 끄기");
        break;
    case ID_MENU_FILE_INFO: ShowFileInfo(); break;
    }
}
static void ShowPopupMenu(HMENU menu, int x, int y) {
    g_menuOpen = true;
    // Only lay out when the bar was actually hidden (fullscreen
    // auto-hide). Running Layout on every right-click moved and
    // re-raised every bar control, so the buttons flickered
    // like they were being recreated (v2.0.37 user report).
    bool barWasShown = BarShown();
    g_barVisible = true;
    if (!barWasShown) Layout();
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                             x, y, 0, g_main, nullptr);
    DestroyMenu(menu);
    g_menuOpen = false;
    g_lastMouseMs = NowMs();
    GetCursorPos(&g_lastMousePos);
    HWND fgBefore = GetForegroundWindow();
    if (cmd) HandleMenuCommand(cmd);
    // v2.0.27 root cause (user: editor opens then gets pushed behind
    // the video): this unconditional SetFocus(g_main) re-activated
    // the main window right after a command opened a modeless window
    // (자막 편집기/설정/추출), raising the video over it. Only take
    // focus back when the command did not foreground another window.
    HWND fgAfter = GetForegroundWindow();
    if (!fgAfter || fgAfter == g_main || fgAfter == fgBefore)
        SetFocus(g_main);
}
static void ShowButtonMenu(HWND btn, HMENU menu) {
    RECT rc;
    GetWindowRect(btn, &rc);
    ShowPopupMenu(menu, rc.left, rc.top);
}
static void ShowContextMenu(int x, int y) {
    ShowPopupMenu(BuildContextMenu(), x, y);
}

// ---------- playlist window (separate, docked, magnetic) ----------
static HWND g_playlistList = nullptr;
static int g_dockSide = 0;  // 0 detached, 1 right, 2 left
static bool g_playlistRefreshing = false;
static const int PLAYLIST_W = 280;  // at 96 DPI
static int PlaylistW() { return DpiScale(PLAYLIST_W, g_dpi); }

static void RefreshPlaylistUi() {
    if (!g_playlistList) return;
    g_playlistRefreshing = true;
    SendMessageW(g_playlistList, LB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < g_playlist.size(); i++) {
        std::wstring label = BaseName(g_playlist[i]);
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
    int x = (side == 1) ? mr.right : mr.left - PlaylistW();
    if (side == 1 && x + PlaylistW() > mi.rcWork.right &&
        mr.left - PlaylistW() >= mi.rcWork.left) {
        side = 2;
        x = mr.left - PlaylistW();
    } else if (side == 2 && x < mi.rcWork.left &&
               mr.right + PlaylistW() <= mi.rcWork.right) {
        side = 1;
        x = mr.right;
    }
    x = std::clamp(x, (int)mi.rcWork.left, (int)mi.rcWork.right - PlaylistW());
    g_dockSide = side;
    SetWindowPos(g_playlistWnd, nullptr, x, mr.top, PlaylistW(),
                 mr.bottom - mr.top, SWP_NOZORDER | SWP_NOACTIVATE);
}
static LRESULT CALLBACK PlaylistProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_playlistWnd = hwnd;
        HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);
        g_playlistList = CreateWindowExW(0, L"LISTBOX", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY |
                LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS,
            0, 0, 100, 100, hwnd, (HMENU)1, inst, nullptr);
        ApplyThemeChrome(hwnd);
        if (g_font) SendMessageW(g_playlistList, WM_SETFONT, (WPARAM)g_font, TRUE);
        DragAcceptFiles(hwnd, TRUE);
        RefreshPlaylistUi();
        return 0;
    }
    case WM_SIZE: {
        int pad = DpiScale(6, g_dpi);
        if (g_playlistList)
            MoveWindow(g_playlistList, pad, pad,
                       std::max(0, (int)LOWORD(lp) - pad * 2),
                       std::max(0, (int)HIWORD(lp) - pad * 2), TRUE);
        return 0;
    }
    case WM_ERASEBKGND: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect((HDC)wp, &rc, ListBrush());
        return 1;
    }
    case WM_CTLCOLORLISTBOX: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, Theme().listText);
        SetBkColor(dc, Theme().listBg);
        return (LRESULT)ListBrush();
    }
    case WM_MEASUREITEM: {
        auto* mis = (MEASUREITEMSTRUCT*)lp;
        if (mis->CtlID == 1) { mis->itemHeight = (UINT)DpiScale(32, g_dpi); return TRUE; }
        return FALSE;
    }
    case WM_DRAWITEM: {
        auto* dis = (DRAWITEMSTRUCT*)lp;
        if (dis->CtlID != 1) return FALSE;
        const ThemePalette& t = Theme();
        bool sel = (dis->itemState & ODS_SELECTED) != 0;
        // v2.0.29: rounded selection pill inset from the row, drawn
        // play marker for the current track, no dotted focus rect.
        HBRUSH bg = CreateSolidBrush(t.listBg);
        FillRect(dis->hDC, &dis->rcItem, bg);
        DeleteObject(bg);
        if (dis->itemID == (UINT)-1) return TRUE;
        RECT pill = dis->rcItem;
        InflateRect(&pill, -DpiScale(2, g_dpi), -DpiScale(2, g_dpi));
        if (sel) {
            HBRUSH sb = CreateSolidBrush(t.listSelBg);
            HPEN op = (HPEN)SelectObject(dis->hDC,
                                         GetStockObject(NULL_PEN));
            HBRUSH ob = (HBRUSH)SelectObject(dis->hDC, sb);
            RoundRect(dis->hDC, pill.left, pill.top, pill.right,
                      pill.bottom, DpiScale(8, g_dpi),
                      DpiScale(8, g_dpi));
            SelectObject(dis->hDC, ob);
            SelectObject(dis->hDC, op);
            DeleteObject(sb);
        }
        bool current = (int)dis->itemID == g_playIndex;
        if (current) {
            RECT marker{pill.left + DpiScale(4, g_dpi), pill.top,
                        pill.left + DpiScale(24, g_dpi), pill.bottom};
            DrawBarIcon(dis->hDC, marker, ICON_PLAY,
                        sel ? t.listSelText : t.accent, g_dpi,
                        sel ? t.listSelBg : t.listBg);
        }
        wchar_t buf[512] = {};
        SendMessageW(g_playlistList, LB_GETTEXT, dis->itemID, (LPARAM)buf);
        SetBkMode(dis->hDC, TRANSPARENT);
        SetTextColor(dis->hDC, sel ? t.listSelText : t.listText);
        if (current && g_fontSemi) SelectObject(dis->hDC, g_fontSemi);
        else if (g_font) SelectObject(dis->hDC, g_font);
        RECT tr = pill;
        tr.left += DpiScale(28, g_dpi);
        tr.right -= DpiScale(8, g_dpi);
        tr.top += 1;
        DrawTextW(dis->hDC, buf, -1, &tr,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS |
                      DT_NOPREFIX);
        if ((dis->itemState & ODS_FOCUS) && !sel) {
            LOGBRUSH lb{BS_SOLID, t.accent, 0};
            HPEN ring = ExtCreatePen(PS_SOLID | PS_GEOMETRIC, 2, &lb, 0,
                                     nullptr);
            HPEN op = (HPEN)SelectObject(dis->hDC, ring);
            HBRUSH ob = (HBRUSH)SelectObject(
                dis->hDC, GetStockObject(NULL_BRUSH));
            RoundRect(dis->hDC, pill.left, pill.top, pill.right,
                      pill.bottom, DpiScale(8, g_dpi),
                      DpiScale(8, g_dpi));
            SelectObject(dis->hDC, ob);
            SelectObject(dis->hDC, op);
            DeleteObject(ring);
        }
        return TRUE;
    }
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
    case WM_RBUTTONUP: {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        LRESULT hit = SendMessageW(g_playlistList, LB_ITEMFROMPOINT, 0,
                                   MAKELPARAM(pt.x, pt.y));
        int sel = (int)LOWORD(hit);
        bool outside = HIWORD(hit) != 0;
        if (!outside && sel >= 0 && sel < (int)g_playlist.size())
            SendMessageW(g_playlistList, LB_SETCURSEL, sel, 0);
        else
            sel = -1;
        HMENU m = CreatePopupMenu();
        UINT f = MF_STRING | (sel < 0 ? MF_GRAYED : 0);
        AppendMenuW(m, f, ID_PL_PLAY, L"재생");
        AppendMenuW(m, f, ID_PL_REMOVE, L"목록에서 제거");
        AppendMenuW(m, f, ID_PL_EXPLORER, L"파일 위치 탐색기로 열기");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, ID_MENU_SORT_ASC, L"이름순 정렬");
        AppendMenuW(m, MF_STRING, ID_MENU_SORT_DESC, L"이름 역순 정렬");
        AppendMenuW(m, MF_STRING | (g_set.shuffle ? MF_CHECKED : 0),
                    ID_MENU_SHUFFLE, L"섞기 (끝나면 무작위 다음)");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, ID_MENU_PLAYLIST_SAVE,
                    L"재생목록 저장 (.m3u8)…");
        POINT sp = pt;
        ClientToScreen(hwnd, &sp);
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                 sp.x, sp.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        if (cmd == ID_PL_PLAY && sel >= 0) {
            LoadFileAt(sel);
        } else if (cmd == ID_PL_REMOVE && sel >= 0) {
            if (sel == g_playIndex) {
                SetStatusNote(L"재생 중인 항목은 목록에서 제거할 수 없습니다");
            } else {
                std::wstring removed = g_playlist[sel];
                g_playlist.erase(g_playlist.begin() + sel);
                if (sel < g_playIndex) g_playIndex--;
                RefreshPlaylistUi();
                SetStatusNote(L"목록에서 제거: " + BaseName(removed));
            }
        } else if (cmd == ID_PL_EXPLORER && sel >= 0) {
            std::wstring arg = L"/select,\"" + g_playlist[sel] + L"\"";
            ShellExecuteW(hwnd, L"open", L"explorer.exe", arg.c_str(),
                          nullptr, SW_SHOWNORMAL);
        } else if (cmd) {
            HandleMenuCommand(cmd);
        }
        return 0;
    }
    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);
        g_dockSide = 0;
        InvalidateBarButtons();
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
            0, 0, PlaylistW(), DpiScale(480, g_dpi), g_main, nullptr, inst, nullptr);
        if (!g_playlistWnd) return;
        g_dockSide = 1;
        DockPlaylistToMain();
        ShowWindow(g_playlistWnd, SW_SHOW);
        RefreshPlaylistUi();
        InvalidateBarButtons();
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
    InvalidateBarButtons();  // 목록 버튼 켜짐 색 갱신
    SetFocus(g_main);
}

// ---------- settings dialog (left tab list, confirm applies) ----------
// PotPlayer-style tabs: 일반/재생/영상/소리/자막/음성인식·번역/
// 동영상 파일 연결/음악 파일 연결/스킨·화면/단축키/정보 (단축키 tab
// v2.0.28, user: hotkey settings belong in the settings window).
// Every control here is
// wired to a real setting; nothing is decorative. All controls are
// created once and shown/hidden per tab, so values survive tab switches.
// 확인 collects every tab and applies; 취소/X discards everything
// (action buttons like 업데이트 확인/자막 설정 열기 act immediately, as
// they are actions, not settings).
enum {
    SID_TABS = 4000, SID_OK, SID_CANCEL,
    SID_START_MODE, SID_RECENT_ON, SID_RECENT_CLEAR, SID_UPDATE_AUTO,
    SID_SINGLE_INSTANCE,
    SID_SKIP, SID_RATE, SID_RESUME, SID_REPEAT,
    SID_ASPECT, SID_ROTATION, SID_BRIGHT, SID_CONTRAST, SID_SATURATION,
    SID_VIDEO_RESET,
    SID_LOUDNORM, SID_AUDIO_DELAY,
    SID_CC, SID_SUB_AUTO, SID_SUB_SIZE, SID_SUB_POS, SID_SUB_COLOR,
    SID_SUB_DELAY,
    SID_CAPTION_TOGGLE, SID_TRANSLATE_TOGGLE, SID_CAPTION_LANG,
    SID_TRANSLATE_LANG, SID_CAPTION,
    SID_ASSOC_VIDEO_ALL, SID_ASSOC_VIDEO_NONE, SID_ASSOC_AUDIO_ALL,
    SID_ASSOC_AUDIO_NONE, SID_ASSOC_VIDEO_BASE = 4100,
    SID_ASSOC_AUDIO_BASE = 4200,
    SID_THEME = 4300, SID_BAR_AUTOHIDE, SID_ALWAYS_TOP,  // after assoc bases
    SID_PROGRAMS_LINK, SID_LICENSE_OPEN, SID_UPDATE_CHECK,
    SID_UPDATE_INSTALL,
    SID_SUB_TR_SOURCE, SID_SUB_TRANSLATE,  // after assoc bases (4100/4200)
    SID_WHISPER_MODEL, SID_WHISPER_LANG, SID_WHISPER_AUTO_TR,
    SID_WHISPER_GENERATE, SID_SUB_FORMAT,
    SID_GAMMA, SID_FLIP_H, SID_FLIP_V, SID_DEINTERLACE, SID_TONE,
    SID_EQ, SID_CHANNEL, SID_TRAY, SID_WHISPER_DEVICE,
    SID_HOTKEY_LIST, SID_HOTKEY_CHANGE, SID_HOTKEY_RESET,
    SID_ICONSET, SID_AUDIO_DEVICE,
    SID_APPLY, SID_SUB_BACK_ON, SID_SUB_BACK_COLOR, SID_SUB_BACK_OPACITY,
    SID_ASSOC_SETTINGS
};
static const int kSettingsHotkeyTab = 9;
static const int kSettingsInfoTab = 10;
static const wchar_t* kSettingsTabs[] = {
    L"일반", L"재생", L"영상", L"소리", L"자막", L"음성인식·번역",
    L"동영상 파일 연결", L"음악 파일 연결", L"스킨·화면", L"단축키",
    L"정보"};
static const int kSettingsTabCount = 11;
static HWND g_settingsWnd = nullptr;
static HWND g_setTabList = nullptr;
static std::vector<std::pair<HWND, int>> g_setTabControls;
static int g_setCurrentTab = 0;
static Settings g_setDraft;  // snapshot at open; controls edit from this
static bool g_clearRecentPending = false;
struct SetCtls {
    HWND startMode = nullptr, recentOn = nullptr, recentInfo = nullptr;
    HWND updateAuto = nullptr, singleInstance = nullptr;
    HWND skip = nullptr, rate = nullptr, resume = nullptr, repeat = nullptr;
    HWND aspect = nullptr, rotation = nullptr;
    HWND bright = nullptr, contrast = nullptr, saturation = nullptr;
    HWND brightVal = nullptr, contrastVal = nullptr, saturationVal = nullptr;
    HWND gamma = nullptr, gammaVal = nullptr;
    HWND flipH = nullptr, flipV = nullptr, deinterlace = nullptr;
    HWND tone = nullptr, eq = nullptr, channel = nullptr;
    HWND tray = nullptr;
    HWND audioDevice = nullptr;
    HWND loudnorm = nullptr;
    HWND audioDelay = nullptr, audioDelayVal = nullptr;
    HWND cc = nullptr, subAuto = nullptr;
    HWND subSize = nullptr, subSizeVal = nullptr;
    HWND subPos = nullptr, subPosVal = nullptr;
    HWND subColor = nullptr, subDelay = nullptr, subDelayVal = nullptr;
    HWND subBackOn = nullptr, subBackColor = nullptr;
    HWND subBackOpacity = nullptr, subBackOpacityVal = nullptr;
    HWND subTrSource = nullptr, subTranslateBtn = nullptr;
    HWND subFormat = nullptr;
    HWND captionToggle = nullptr, translateToggle = nullptr;
    HWND captionLang = nullptr, translateLang = nullptr;
    HWND whisperModel = nullptr, whisperLang = nullptr;
    HWND whisperDevice = nullptr;
    HWND whisperModelInfo = nullptr;
    HWND whisperAutoTr = nullptr, whisperBtn = nullptr;
    HWND assocVideo[18] = {};
    HWND assocAudio[10] = {};
    HWND theme = nullptr, iconSet = nullptr;
    HWND barAutoHide = nullptr, alwaysTop = nullptr;
    HWND hotkeyList = nullptr, hotkeyStatus = nullptr;
};
static SetCtls g_ctl;
static std::vector<AudioDevice> g_settingsAudioDevices;  // combo rows
static HWND g_setCaption = nullptr;        // 자막 설정 열기 button
static HWND g_setUpdateStatus = nullptr, g_setUpdateInstall = nullptr;
static std::atomic<bool> g_captionOpening{false};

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
    if (g_ctl.whisperBtn) {
        // Single entry (v2.0.26): always enabled; opens the
        // extraction window (playing file preselected), or the
        // progress window while a job runs.
        std::wstring label;
        bool enabled = false;
        WhisperMenuState(label, enabled);
        EnableWindow(g_ctl.whisperBtn, enabled);
        SetWindowTextW(g_ctl.whisperBtn, label.c_str());
    }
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

// Settings tab item (v2.0.29): navigation-style row -- soft blue
// pill + accent bar when selected, semibold label. Shared with the
// selftest design capture.
static void DrawSettingsTabItem(HDC dc, const RECT& rc,
                                const wchar_t* text, bool sel, int dpi,
                                HFONT font, HFONT fontSemi) {
    FillRect(dc, &rc, DialogBrush());
    RECT pill = rc;
    InflateRect(&pill, -DpiScale(2, dpi), -DpiScale(2, dpi));
    if (sel) {
        HBRUSH sb = CreateSolidBrush(kDlgSelBg);
        HPEN op = (HPEN)SelectObject(dc, GetStockObject(NULL_PEN));
        HBRUSH ob = (HBRUSH)SelectObject(dc, sb);
        RoundRect(dc, pill.left, pill.top, pill.right, pill.bottom,
                  DpiScale(8, dpi), DpiScale(8, dpi));
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(sb);
        RECT bar{pill.left + DpiScale(4, dpi),
                 pill.top + DpiScale(7, dpi),
                 pill.left + DpiScale(7, dpi),
                 pill.bottom - DpiScale(7, dpi)};
        HBRUSH ab = CreateSolidBrush(kDlgAccent);
        HPEN op2 = (HPEN)SelectObject(dc, GetStockObject(NULL_PEN));
        HBRUSH ob2 = (HBRUSH)SelectObject(dc, ab);
        RoundRect(dc, bar.left, bar.top, bar.right, bar.bottom,
                  DpiScale(3, dpi), DpiScale(3, dpi));
        SelectObject(dc, ob2);
        SelectObject(dc, op2);
        DeleteObject(ab);
    }
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, kDlgText);
    if (sel && fontSemi) SelectObject(dc, fontSemi);
    else if (font) SelectObject(dc, font);
    RECT tr = pill;
    tr.left += DpiScale(16, dpi);
    tr.top += 1;
    DrawTextW(dc, text, -1, &tr,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}
static void ShowSettingsTab(int tab) {
    g_setCurrentTab = tab;
    for (auto& c : g_setTabControls)
        ShowWindow(c.first, c.second == tab ? SW_SHOW : SW_HIDE);
    if (g_setTabList)
        SendMessageW(g_setTabList, LB_SETCURSEL, tab, 0);
}
static void UpdateSliderLabels() {
    auto setVal = [](HWND label, HWND slider, const wchar_t* unit) {
        if (!label || !slider) return;
        int v = (int)SendMessageW(slider, TBM_GETPOS, 0, 0);
        SetWindowTextW(label, (std::to_wstring(v) + unit).c_str());
    };
    setVal(g_ctl.brightVal, g_ctl.bright, L"");
    setVal(g_ctl.contrastVal, g_ctl.contrast, L"");
    setVal(g_ctl.saturationVal, g_ctl.saturation, L"");
    setVal(g_ctl.gammaVal, g_ctl.gamma, L"");
    setVal(g_ctl.audioDelayVal, g_ctl.audioDelay, L" ms");
    setVal(g_ctl.subSizeVal, g_ctl.subSize, L"");
    setVal(g_ctl.subPosVal, g_ctl.subPos, L"");
    setVal(g_ctl.subDelayVal, g_ctl.subDelay, L" ms");
    setVal(g_ctl.subBackOpacityVal, g_ctl.subBackOpacity, L" %");
}
static bool CtlChecked(HWND c) {
    return c && SendMessageW(c, BM_GETCHECK, 0, 0) == BST_CHECKED;
}
static int CtlSel(HWND c, int fallback) {
    if (!c) return fallback;
    int sel = (int)SendMessageW(c, CB_GETCURSEL, 0, 0);
    return sel < 0 ? fallback : sel;
}
static int CtlSlider(HWND c, int fallback) {
    return c ? (int)SendMessageW(c, TBM_GETPOS, 0, 0) : fallback;
}
// Collect every tab's controls into a Settings copy + association checks.
static void CollectSettingsDraft(Settings& d, bool* videoChecked,
                                 bool* audioChecked) {
    d = g_setDraft;
    d.startMode = CtlSel(g_ctl.startMode, d.startMode);
    d.recentOn = CtlChecked(g_ctl.recentOn);
    d.updateAuto = CtlChecked(g_ctl.updateAuto);
    d.singleInstance = CtlChecked(g_ctl.singleInstance);
    int skipSel = CtlSel(g_ctl.skip, 1);
    d.skipSec = skipSel == 0 ? 5 : (skipSel == 2 ? 30 : 10);
    int rateSel = CtlSel(g_ctl.rate, 2);
    if (rateSel >= 0 && rateSel < kRateCount) d.defaultRate = kRates[rateSel];
    d.resumePos = CtlChecked(g_ctl.resume);
    d.repeatMode = CtlSel(g_ctl.repeat, d.repeatMode);
    d.aspectMode = CtlSel(g_ctl.aspect, d.aspectMode);
    int rotSel = CtlSel(g_ctl.rotation, 0);
    d.rotation = rotSel * 90;
    d.brightness = CtlSlider(g_ctl.bright, d.brightness);
    d.contrast = CtlSlider(g_ctl.contrast, d.contrast);
    d.saturation = CtlSlider(g_ctl.saturation, d.saturation);
    d.gamma = CtlSlider(g_ctl.gamma, d.gamma);
    d.flipH = CtlChecked(g_ctl.flipH);
    d.flipV = CtlChecked(g_ctl.flipV);
    d.deinterlace = CtlChecked(g_ctl.deinterlace);
    d.toneMapping = CtlSel(g_ctl.tone, d.toneMapping);
    {
        int devSel = CtlSel(g_ctl.audioDevice, -1);
        if (devSel >= 0 && devSel < (int)g_settingsAudioDevices.size()) {
            d.audioDevice = g_settingsAudioDevices[devSel].name;
            d.audioDeviceLabel = g_settingsAudioDevices[devSel].desc;
        }
    }
    d.eqPreset = CtlSel(g_ctl.eq, d.eqPreset);
    d.channelMix = CtlSel(g_ctl.channel, d.channelMix);
    d.trayMinimize = CtlChecked(g_ctl.tray);
    d.loudnorm = CtlChecked(g_ctl.loudnorm);
    d.audioDelayMs = CtlSlider(g_ctl.audioDelay, d.audioDelayMs);
    d.ccOn = CtlChecked(g_ctl.cc);
    d.subAutoLoad = CtlChecked(g_ctl.subAuto);
    d.subFontSize = CtlSlider(g_ctl.subSize, d.subFontSize);
    d.subPos = CtlSlider(g_ctl.subPos, d.subPos);
    d.subColor = CtlSel(g_ctl.subColor, d.subColor);
    d.subBackOn = CtlChecked(g_ctl.subBackOn);
    d.subBackColor = CtlSel(g_ctl.subBackColor, d.subBackColor);
    d.subBackOpacity = CtlSlider(g_ctl.subBackOpacity, d.subBackOpacity);
    d.subDelayMs = CtlSlider(g_ctl.subDelay, d.subDelayMs);
    {
        int srcSel = CtlSel(g_ctl.subTrSource, 0);
        d.subTranslateSource =
            srcSel <= 0 ? "auto"
                        : kLangOptions[std::min(srcSel - 1, kLangCount - 1)]
                              .targetCode;
    }
    d.subFileFormat = CtlSel(g_ctl.subFormat, 0) == 1 ? "srt" : "smi";
    d.captionOn = CtlChecked(g_ctl.captionToggle);
    d.translateOn = CtlChecked(g_ctl.translateToggle);
    int capLang = CtlSel(g_ctl.captionLang, 0);
    if (capLang >= 0 && capLang < kLangCount)
        d.captionLang = kLangOptions[capLang].captionCode;
    int trLang = CtlSel(g_ctl.translateLang, 0);
    if (trLang >= 0 && trLang < kLangCount)
        d.translateLang = kLangOptions[trLang].targetCode;
    {
        int modelSel = CtlSel(g_ctl.whisperModel, 0);
        if (modelSel >= 0 && modelSel < kWhisperModelCount)
            d.whisperModel = kWhisperModels[modelSel].id;
        int langSel = CtlSel(g_ctl.whisperLang, 0);
        d.whisperLang =
            langSel <= 0
                ? "auto"
                : kLangOptions[std::min(langSel - 1, kLangCount - 1)]
                      .targetCode;
        int devSel = CtlSel(g_ctl.whisperDevice, 0);
        d.whisperDevice = devSel == 1 ? "gpu" : (devSel == 2 ? "cpu" : "auto");
        d.whisperAutoTranslate = CtlChecked(g_ctl.whisperAutoTr);
    }
    int themeSel = CtlSel(g_ctl.theme, ThemeIndexFromName(d.theme));
    if (themeSel >= 0 && themeSel < kThemeCount)
        d.theme = kThemes[themeSel].id;
    int iconSel = CtlSel(g_ctl.iconSet, IconSetIndexFromName(d.iconSet));
    if (iconSel >= 0 && iconSel < kIconSetCount)
        d.iconSet = kIconSets[iconSel].id;
    d.barAutoHide = CtlChecked(g_ctl.barAutoHide);
    d.alwaysOnTop = CtlChecked(g_ctl.alwaysTop);
    // 단축키 tab draft (v2.0.28): applied on 확인, discarded on 취소.
    d.keyMute = g_hotkeyDraft[0];
    d.keyTop = g_hotkeyDraft[1];
    d.keyBookmark = g_hotkeyDraft[2];
    d.keyFull = g_hotkeyDraft[3];
    d.keyOpen = g_hotkeyDraft[4];
    for (int i = 0; i < kVideoExtCount; i++)
        videoChecked[i] = CtlChecked(g_ctl.assocVideo[i]);
    for (int i = 0; i < kAudioExtCount; i++)
        audioChecked[i] = CtlChecked(g_ctl.assocAudio[i]);
}
// 확인: apply the collected draft everywhere it takes effect.
static void ApplySettingsDraft(const Settings& draft,
                               const bool* videoChecked,
                               const bool* audioChecked,
                               bool clearRecent) {
    Settings old = g_set;
    Settings d = draft;
    // Live state that may have moved while the dialog was open wins over
    // the snapshot taken at open.
    d.volume = old.volume;
    d.muted = old.muted;
    // Modeless settings (v2.0.18): anything the user changed live
    // (menu/keys/buttons) while this window was open wins over the
    // snapshot, unless they also changed it here (then this wins).
#define KEEP_LIVE(field)                                               \
    if (d.field == g_setDraft.field && old.field != g_setDraft.field) \
        d.field = old.field
    KEEP_LIVE(captionOn);
    KEEP_LIVE(ccOn);
    KEEP_LIVE(subDelayMs);
    KEEP_LIVE(flipH);
    KEEP_LIVE(flipV);
    KEEP_LIVE(deinterlace);
    KEEP_LIVE(theme);
    KEEP_LIVE(iconSet);
    KEEP_LIVE(defaultRate);
    KEEP_LIVE(whisperModel);
    KEEP_LIVE(whisperLang);
    KEEP_LIVE(whisperDevice);
    KEEP_LIVE(subFileFormat);
    KEEP_LIVE(repeatMode);
    KEEP_LIVE(shuffle);
    KEEP_LIVE(alwaysOnTop);
    KEEP_LIVE(audioDevice);
    KEEP_LIVE(audioDeviceLabel);
    KEEP_LIVE(barAutoHide);
    KEEP_LIVE(subBackOn);
    KEEP_LIVE(subBackColor);
    KEEP_LIVE(subBackOpacity);
    KEEP_LIVE(keyMute);
    KEEP_LIVE(keyTop);
    KEEP_LIVE(keyBookmark);
    KEEP_LIVE(keyFull);
    KEEP_LIVE(keyOpen);
#undef KEEP_LIVE
    d.lastFile = old.lastFile;
    d.lastPos = old.lastPos;
    d.lastDur = old.lastDur;
    d.recent = clearRecent ? std::vector<std::wstring>() : old.recent;
    d.resume = old.resume;
    d.bookmarks = old.bookmarks;
    g_set = d;
    ApplyFileAssocSelection(videoChecked, audioChecked);  // sets fileAssoc
    SaveSettings();
    ApplyTheme(ThemeIndexFromName(d.theme));  // 확인: preview becomes saved
    ApplyIconSet(IconSetIndexFromName(d.iconSet));
    ApplyMpvSettings();
    if (d.audioDevice != old.audioDevice && !g_audioDeviceMissing) {
        for (auto& dev : ListAudioDevices())
            if (dev.name == d.audioDevice)
                SetStatusNote(L"오디오 출력장치: " + dev.label);
    }
    ApplyVolume();
    if (d.ccOn != old.ccOn || d.subAutoLoad != old.subAutoLoad) {
        RefreshTracks();
        ApplySubtitleSelection();
    }
    if (std::fabs(d.defaultRate - old.defaultRate) > 0.001)
        SetRate(d.defaultRate);
    bool hasFile;
    { std::lock_guard<std::mutex> lk(g_st.mu); hasFile = g_st.hasFile; }
    if (hasFile && (d.loudnorm != old.loudnorm ||
                    d.audioDelayMs != old.audioDelayMs ||
                    d.eqPreset != old.eqPreset ||
                    d.channelMix != old.channelMix)) {
        // Restart the Chrome stream so the new filter/delay applies now
        // instead of at the next file.
        SendLoadCmd(g_mpv.GetDouble("time-pos", 0),
                    !g_mpv.GetFlag("pause", false));
        g_lastCorrectionMs = NowMs();
    }
    // Only touch the main window's z-order band when 항상 위에
    // actually changed (v2.0.37). The old unconditional
    // HWND_NOTOPMOST call raised the main window to the top of
    // the non-topmost band on every 확인/적용, pushing the
    // unowned settings window behind it on 적용 -- the user
    // thought 적용 had closed the window ("창이 뒤로 넘어가서
    // 닫힌줄알았네"). SWP_NOACTIVATE does not stop the raise.
    if (g_main && !g_fullscreen && d.alwaysOnTop != old.alwaysOnTop)
        SetWindowPos(g_main, d.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST,
                     0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (d.updateAuto && !old.updateAuto) StartUpdateCheck();
    CaptionPrefs newPrefs = CaptionPrefsFromSettings();
    CaptionPrefs oldPrefs{true, old.translateOn, old.captionLang,
                          old.translateLang};
    if (d.captionOn != old.captionOn) {
        // Same path as the main-bar toggle: hide/show the bubble.
        ApplyCaptionToggleState(old.captionOn);
    }
    if (newPrefs != oldPrefs) {
        // Language/translate change (independent of the toggle):
        // re-assert prefs; reload the audio page so recognition
        // restarts with the new language. With the toggle off and
        // Chrome not running this is skipped inside
        // RequestCaptionPrefApply (no Chrome launch just for prefs);
        // the saved values apply when captions are turned on.
        CaptionPrefs prev = oldPrefs;
        prev.captionOn = d.captionOn;  // revert must not undo the toggle
        RequestCaptionPrefApply(newPrefs, prev, true);
    }
    if (g_main) RefreshUi();
}

// Live preview of the subtitle style controls (v2.0.36): size,
// position, color and the background box apply to mpv as soon as
// they change, like the theme preview. Nothing is saved until
// 확인/적용; 취소/X reverts by re-applying the saved settings.
static void PreviewSubtitleStyle() {
    if (!g_mpv.h) return;
    char b[64];
    snprintf(b, sizeof b, "%d", CtlSlider(g_ctl.subSize, g_set.subFontSize));
    g_mpv.SetProp("sub-font-size", b);
    snprintf(b, sizeof b, "%d", CtlSlider(g_ctl.subPos, g_set.subPos));
    g_mpv.SetProp("sub-pos", b);
    int colorSel = std::clamp(CtlSel(g_ctl.subColor, g_set.subColor), 0, 3);
    g_mpv.SetProp("sub-color", kSubColors[colorSel].hex);
    g_mpv.SetProp("sub-border-style",
                  CtlChecked(g_ctl.subBackOn) ? "background-box"
                                              : "outline-and-shadow");
    g_mpv.SetProp("sub-back-color",
                  SubBackColorValue(
                      CtlSel(g_ctl.subBackColor, g_set.subBackColor),
                      CtlSlider(g_ctl.subBackOpacity,
                                g_set.subBackOpacity)));
}
// Keep the settings window in front of the main window
// (v2.0.37). It is unowned/modeless, so its z-order is
// independent: anything that raises the main window (always-
// on-top band change on 적용, fullscreen topmost) would bury
// it. Raise it into the same band the main window is in --
// topmost only while the main window is topmost (항상 위에 or
// fullscreen), otherwise the top of the non-topmost band,
// which also clears a topmost state left by an earlier 적용.
static void RaiseSettingsWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    SetWindowPos(hwnd,
                 (g_fullscreen || g_set.alwaysOnTop) ? HWND_TOPMOST
                                                     : HWND_NOTOPMOST,
                 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetForegroundWindow(hwnd);
}
static LRESULT CALLBACK SettingsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CTLCOLORLISTBOX:
        if ((HWND)lp == g_setTabList) {
            SetBkColor((HDC)wp, kDlgBg);
            return (LRESULT)DialogBrush();
        }
        return DialogCtlColor(msg, wp);
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
    case WM_CTLCOLOREDIT:
        return DialogCtlColor(msg, wp);
    case WM_CREATE: {
        g_settingsWnd = hwnd;
        g_setDraft = g_set;
        InitHotkeyDraft();  // 단축키 tab draft (v2.0.28)
        g_clearRecentPending = false;
        g_ctl = SetCtls();
        g_setTabControls.clear();
        HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);
        // DPI-scaled layout (client size is 784x568 at 96 DPI; see
        // CreateSettingsWindow). Coordinates below are 96-DPI units.
        int dpi = DpiForAnchor(hwnd);
        auto S = [dpi](int v) { return DpiScale(v, dpi); };
        static HFONT scaledFont = nullptr;
        static int scaledFontDpi = 0;
        if (!scaledFont || scaledFontDpi != dpi) {
            if (scaledFont) DeleteObject(scaledFont);
            scaledFont = MakeDpiFont(dpi);
            scaledFontDpi = dpi;
        }
        HFONT font = scaledFont;
        auto mk = [&](int tab, const wchar_t* cls, const wchar_t* text,
                      DWORD style, int x, int y, int w, int h, int id) {
            HWND c = CreateWindowExW(0, cls, text, WS_CHILD | style,
                                     S(x), S(y), S(w), S(h), hwnd,
                                     (HMENU)(intptr_t)id, inst, nullptr);
            if (font) SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
            if (tab >= 0) g_setTabControls.push_back({c, tab});
            return c;
        };
        const int PX = 200, PW = 568;       // right panel
        const int IX = 220, IW = 528;       // inner area
        const int LX = 220, CX = 400;       // label / control columns
        static HFONT semiFont = nullptr;
        static int semiFontDpi = 0;
        if (!semiFont || semiFontDpi != dpi) {
            if (semiFont) DeleteObject(semiFont);
            semiFont = MakeUiFont(dpi, 14, FW_SEMIBOLD);
            semiFontDpi = dpi;
        }
        auto group = [&](int tab) {
            HWND g = mk(tab, L"BUTTON", kSettingsTabs[tab], BS_GROUPBOX,
                        PX, 16, PW, 488, 0);
            if (semiFont) SendMessageW(g, WM_SETFONT, (WPARAM)semiFont, TRUE);
        };
        auto note = [&](int tab, const wchar_t* text, int y, int h = 36) {
            mk(tab, L"STATIC", text, 0, IX, y, IW, h, 0);
        };
        auto check = [&](int tab, const wchar_t* text, int y, bool on, int id) {
            HWND c = mk(tab, L"BUTTON", text, BS_AUTOCHECKBOX | WS_TABSTOP,
                        IX, y, IW, 24, id);
            SendMessageW(c, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
            return c;
        };
        auto combo = [&](int tab, const wchar_t* label, int y,
                         const std::vector<const wchar_t*>& items, int sel,
                         int id) {
            mk(tab, L"STATIC", label, 0, LX, y + 5, 172, 20, 0);
            HWND c = mk(tab, L"COMBOBOX", L"",
                        CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL,
                        CX, y, 348, 240, id);
            for (auto it : items)
                SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)it);
            SendMessageW(c, CB_SETCURSEL, sel, 0);
            return c;
        };
        auto slider = [&](int tab, const wchar_t* label, int y, int lo,
                          int hi, int val, int id, HWND& valLabel) {
            mk(tab, L"STATIC", label, 0, LX, y + 6, 172, 20, 0);
            HWND c = mk(tab, L"msctls_trackbar32", L"",
                        TBS_HORZ | WS_TABSTOP, CX, y, 252, 28, id);
            SendMessageW(c, TBM_SETRANGE, TRUE, MAKELPARAM(lo, hi));
            SendMessageW(c, TBM_SETPOS, TRUE, val);
            valLabel = mk(tab, L"STATIC", L"", 0, CX + 260, y + 6, 88, 20, 0);
            return c;
        };
        auto button = [&](int tab, const wchar_t* text, int x, int y, int w,
                          int id) {
            return mk(tab, L"BUTTON", text, BS_PUSHBUTTON | WS_TABSTOP,
                      x, y, w, 32, id);
        };

        // left tab list + 확인/적용/취소 (always visible, tab = -1).
        // 확인 applies and closes, 적용 applies and keeps the
        // window open, 취소 discards (v2.0.36 user request).
        g_setTabList = CreateWindowExW(
            0, L"LISTBOX", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | LBS_NOTIFY |
                LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS,
            S(16), S(16), S(172), S(488), hwnd, (HMENU)(intptr_t)SID_TABS,
            inst, nullptr);
        if (font) SendMessageW(g_setTabList, WM_SETFONT, (WPARAM)font, TRUE);
        for (int i = 0; i < kSettingsTabCount; i++)
            SendMessageW(g_setTabList, LB_ADDSTRING, 0,
                         (LPARAM)kSettingsTabs[i]);
        mk(-1, L"BUTTON", L"확인", BS_DEFPUSHBUTTON | WS_TABSTOP | WS_VISIBLE,
           488, 516, 88, 36, SID_OK);
        mk(-1, L"BUTTON", L"적용", BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE,
           584, 516, 88, 36, SID_APPLY);
        mk(-1, L"BUTTON", L"취소", BS_PUSHBUTTON | WS_TABSTOP | WS_VISIBLE,
           680, 516, 88, 36, SID_CANCEL);

        // ---- 0 일반 ----
        group(0);
        {
            int y = 44;
            g_ctl.startMode = combo(0, L"시작 시 동작:", y,
                {L"빈 화면", L"마지막 파일 이어보기", L"파일 열기 창 띄우기"},
                g_set.startMode, SID_START_MODE);
            y += 40;
            g_ctl.recentOn = check(0, L"최근 파일 목록 기록 (우클릭 메뉴에 표시)",
                                   y, g_set.recentOn, SID_RECENT_ON);
            y += 32;
            g_ctl.recentInfo = mk(0, L"STATIC", L"", 0, IX, y + 4, 320, 20, 0);
            SetWindowTextW(g_ctl.recentInfo,
                (L"최근 파일 " + std::to_wstring(g_set.recent.size()) +
                 L"개 저장됨").c_str());
            button(0, L"최근 파일 지우기", 584, y, 164, SID_RECENT_CLEAR);
            y += 44;
            g_ctl.updateAuto = check(0, L"업데이트 자동 확인 (시작 10초 후, 30분마다)",
                                     y, g_set.updateAuto, SID_UPDATE_AUTO);
            y += 32;
            g_ctl.singleInstance = check(0,
                L"단일 인스턴스 (끄면 파일을 열 때 새 창 허용)",
                y, g_set.singleInstance, SID_SINGLE_INSTANCE);
            y += 32;
            g_ctl.tray = check(0,
                L"최소화하면 시스템 트레이로 숨기기 (트레이 아이콘 눌러서 열기)",
                y, g_set.trayMinimize, SID_TRAY);
            y += 36;
            note(0, L"단일 인스턴스 변경은 다음 실행부터 적용됩니다. "
                    L"새 창은 크롬 자막용 프로필을 따로 쓰므로 처음 한 번 "
                    L"언어 팩을 받을 수 있습니다.", y, 52);
        }
        // ---- 1 재생 ----
        group(1);
        {
            int y = 44;
            g_ctl.skip = combo(1, L"스킵 간격:", y,
                {L"5초", L"10초", L"30초"},
                g_set.skipSec == 5 ? 0 : (g_set.skipSec == 30 ? 2 : 1), SID_SKIP);
            y += 40;
            std::vector<const wchar_t*> rates;
            int rateSel = 2;
            static wchar_t rateLabels[8][16];
            for (int i = 0; i < kRateCount; i++) {
                swprintf(rateLabels[i], 16, L"%.2gx", kRates[i]);
                rates.push_back(rateLabels[i]);
                if (std::fabs(g_set.defaultRate - kRates[i]) < 0.001)
                    rateSel = i;
            }
            g_ctl.rate = combo(1, L"기본 배속:", y, rates, rateSel, SID_RATE);
            y += 40;
            g_ctl.resume = check(1, L"이어보기 (파일마다 멈춘 위치 기억)",
                                 y, g_set.resumePos, SID_RESUME);
            y += 32;
            g_ctl.repeat = combo(1, L"반복 재생:", y,
                {L"반복 없음 (목록 한 번 재생)", L"한 파일 반복",
                 L"전체 목록 반복"},
                g_set.repeatMode, SID_REPEAT);
            y += 44;
            note(1, L"이어보기 위치는 재생 중 5초마다 저장되고, 끝까지 본 "
                    L"파일은 처음부터 재생됩니다.", y);
        }
        // ---- 2 영상 ----
        group(2);
        {
            int y = 44;
            g_ctl.aspect = combo(2, L"화면 비율:", y,
                {L"원본 비율", L"16:9", L"4:3", L"꽉 채우기 (늘리기)"},
                g_set.aspectMode, SID_ASPECT);
            y += 40;
            g_ctl.rotation = combo(2, L"회전:", y,
                {L"0도", L"90도", L"180도", L"270도"},
                g_set.rotation / 90, SID_ROTATION);
            y += 48;
            g_ctl.bright = slider(2, L"밝기:", y, -100, 100, g_set.brightness,
                                  SID_BRIGHT, g_ctl.brightVal);
            y += 40;
            g_ctl.contrast = slider(2, L"대비:", y, -100, 100, g_set.contrast,
                                    SID_CONTRAST, g_ctl.contrastVal);
            y += 40;
            g_ctl.saturation = slider(2, L"채도:", y, -100, 100,
                                      g_set.saturation, SID_SATURATION,
                                      g_ctl.saturationVal);
            y += 40;
            g_ctl.gamma = slider(2, L"감마:", y, -100, 100, g_set.gamma,
                                 SID_GAMMA, g_ctl.gammaVal);
            y += 40;
            g_ctl.flipH = check(2, L"좌우 반전", y, g_set.flipH, SID_FLIP_H);
            y += 30;
            g_ctl.flipV = check(2, L"상하 반전", y, g_set.flipV, SID_FLIP_V);
            y += 30;
            g_ctl.deinterlace = check(2, L"디인터레이스 (방송/캠코더 영상)",
                                      y, g_set.deinterlace, SID_DEINTERLACE);
            y += 36;
            g_ctl.tone = combo(2, L"HDR 톤매핑:", y,
                {L"자동", L"끄기 (clip)", L"부드럽게 (mobius)",
                 L"영화처럼 (hable)", L"밝게 (reinhard)"},
                g_set.toneMapping, SID_TONE);
            y += 48;
            button(2, L"영상 설정 초기화", IX, y, 180, SID_VIDEO_RESET);
            y += 44;
            note(2, L"초기화는 이 창의 값만 되돌립니다. 확인을 눌러야 "
                    L"재생 중인 영상에 적용됩니다. 색상 프리셋은 우클릭 "
                    L"영상 메뉴에도 있습니다.", y);
        }
        // ---- 3 소리 ----
        group(3);
        {
            int y = 44;
            // 오디오 출력장치 (v2.0.32): real device names; the
            // system-default entry shows the default device's
            // name + 기본 표시, a disconnected saved device stays
            // listed as such (playback falls back to the default).
            g_settingsAudioDevices = ListAudioDevicesForUi();
            {
                std::vector<std::wstring> labels;
                std::vector<const wchar_t*> items;
                int sel = 0;
                for (size_t i = 0; i < g_settingsAudioDevices.size();
                     i++) {
                    labels.push_back(g_settingsAudioDevices[i].label);
                    if (g_settingsAudioDevices[i].name ==
                        g_set.audioDevice)
                        sel = (int)i;
                }
                for (auto& l : labels) items.push_back(l.c_str());
                g_ctl.audioDevice = combo(3, L"오디오 출력장치:", y,
                                          items, sel,
                                          SID_AUDIO_DEVICE);
                SendMessageW(g_ctl.audioDevice, CB_SETDROPPEDWIDTH,
                             S(480), 0);
            }
            y += 44;
            // Sound always comes from the player (v2.0.30); Chrome
            // listens at minimum volume only while captions are
            // on, and is not even launched while captions are off.
            g_ctl.loudnorm = check(3,
                L"볼륨 정규화 (loudnorm) — 작은 소리도 자막이 듣게 맞춤",
                y, g_set.loudnorm, SID_LOUDNORM);
            y += 36;
            g_ctl.audioDelay = slider(3, L"오디오 지연:", y, -2000, 2000,
                                      g_set.audioDelayMs, SID_AUDIO_DELAY,
                                      g_ctl.audioDelayVal);
            y += 44;
            g_ctl.eq = combo(3, L"이퀄라이저:", y,
                {L"끄기", L"저음 강조", L"고음 강조", L"음성 선명", L"록"},
                g_set.eqPreset, SID_EQ);
            y += 40;
            g_ctl.channel = combo(3, L"채널:", y,
                {L"원본 (스테레오)", L"모노로 합치기", L"좌우 바꾸기"},
                g_set.channelMix, SID_CHANNEL);
            y += 44;
            note(3, L"오디오 출력장치는 확인을 누르면 재생 중에도 "
                    L"바로 그 장치로 바뀝니다. 고른 장치가 사라지면 "
                    L"시스템 기본 장치로 재생하고, 다시 연결되면 "
                    L"돌아갑니다. 소리는 항상 플레이어에서 나옵니다. "
                    L"크롬 자막이 "
                    L"켜져 있을 때만 크롬이 안 들리는 최소 볼륨(0.1%)으로 "
                    L"자막만 듣고, 꺼져 있으면 크롬을 시작하지 않습니다. "
                    L"양수면 소리가 영상보다 늦게, 음수면 먼저 나옵니다. "
                    L"정규화를 끄면 조용한 파일은 실시간 자막이 못 들을 "
                    L"수 있습니다.", y, 88);
        }
        // ---- 4 자막 (내장) ----
        group(4);
        {
            int y = 44;
            g_ctl.cc = check(4, L"내장 자막 켜기 (CC)", y, g_set.ccOn, SID_CC);
            y += 28;
            g_ctl.subAuto = check(4,
                L"같은 이름 자막 파일 자동 로드 (movie.smi)",
                y, g_set.subAutoLoad, SID_SUB_AUTO);
            y += 32;
            g_ctl.subSize = slider(4, L"자막 글자 크기:", y, 20, 100,
                                   g_set.subFontSize, SID_SUB_SIZE,
                                   g_ctl.subSizeVal);
            y += 36;
            g_ctl.subPos = slider(4, L"자막 위치 (100=아래):", y, 50, 110,
                                  g_set.subPos, SID_SUB_POS, g_ctl.subPosVal);
            y += 36;
            std::vector<const wchar_t*> colors;
            for (auto& c : kSubColors) colors.push_back(c.label);
            g_ctl.subColor = combo(4, L"자막 색:", y, colors, g_set.subColor,
                                   SID_SUB_COLOR);
            y += 36;
            // Range grows past ±5s only when the editor align set a
            // larger offset, so fine dragging stays usable (v2.0.27).
            int delayRange = 5000;
            while (delayRange < std::abs(g_set.subDelayMs) &&
                   delayRange < kSubDelayLimitMs)
                delayRange += 5000;
            g_ctl.subDelay = slider(4, L"자막 지연 (+늦게):", y, -delayRange,
                                    delayRange, g_set.subDelayMs,
                                    SID_SUB_DELAY, g_ctl.subDelayVal);
            y += 36;
            // Subtitle background box (v2.0.36, user request):
            // on/off, color and opacity, previewed live on the
            // playing video; saved on 확인/적용.
            g_ctl.subBackOn = check(4, L"자막 뒷배경 켜기", y,
                                    g_set.subBackOn, SID_SUB_BACK_ON);
            y += 28;
            std::vector<const wchar_t*> backColors;
            for (auto& c : kSubBackColors) backColors.push_back(c.label);
            g_ctl.subBackColor = combo(4, L"뒷배경 색:", y, backColors,
                                       g_set.subBackColor,
                                       SID_SUB_BACK_COLOR);
            y += 36;
            g_ctl.subBackOpacity = slider(4, L"뒷배경 불투명도:", y, 0, 100,
                                          g_set.subBackOpacity,
                                          SID_SUB_BACK_OPACITY,
                                          g_ctl.subBackOpacityVal);
            y += 36;
            g_ctl.subFormat = combo(4, L"자막 파일 형식:", y,
                {L"SMI (기본)", L"SRT"},
                g_set.subFileFormat == "srt" ? 1 : 0, SID_SUB_FORMAT);
            y += 36;
            {
                std::vector<const wchar_t*> srcs;
                srcs.push_back(L"자동 감지");
                int srcSel = 0;
                for (int i = 0; i < kLangCount; i++) {
                    srcs.push_back(kLangOptions[i].label);
                    if (g_set.subTranslateSource ==
                        kLangOptions[i].targetCode)
                        srcSel = i + 1;
                }
                g_ctl.subTrSource = combo(4, L"자막 번역 원본 언어:", y,
                                          srcs, srcSel, SID_SUB_TR_SOURCE);
            }
            y += 36;
            g_ctl.subTranslateBtn = button(
                4,
                (L"현재 자막 " + LangLabelForTarget(g_set.translateLang) +
                 L"로 번역")
                    .c_str(),
                IX, y, 260, SID_SUB_TRANSLATE);
            y += 36;
            note(4, L"크기·위치·색·뒷배경은 바꾸는 즉시 미리보기로 "
                    L"적용되고, 확인/적용을 눌러야 저장됩니다. 이미지 "
                    L"자막(PGS/VobSub)은 적용되지 않을 수 있습니다.",
                 y - 4, 40);
        }
        // ---- 5 음성인식·번역 ----
        group(5);
        {
            int y = 44;
            g_ctl.captionToggle = check(5, L"크롬 실시간 자막 켜기", y,
                                        g_set.captionOn, SID_CAPTION_TOGGLE);
            y += 28;
            g_ctl.translateToggle = check(5, L"실시간 번역 켜기", y,
                                          g_set.translateOn,
                                          SID_TRANSLATE_TOGGLE);
            y += 32;
            std::vector<const wchar_t*> langs;
            int capSel = 0, trSel = 0;
            for (int i = 0; i < kLangCount; i++) {
                langs.push_back(kLangOptions[i].label);
                if (g_set.captionLang == kLangOptions[i].captionCode)
                    capSel = i;
                if (g_set.translateLang == kLangOptions[i].targetCode)
                    trSel = i;
            }
            g_ctl.captionLang = combo(5, L"크롬 자막 말하는 언어:", y, langs, capSel,
                                      SID_CAPTION_LANG);
            y += 32;
            g_ctl.translateLang = combo(5, L"크롬 자막 번역 대상:", y, langs,
                                        trSel, SID_TRANSLATE_LANG);
            y += 34;
            g_setCaption = button(5, L"크롬 자막 설정 열기", IX, y, 220,
                                  SID_CAPTION);
            y += 36;
            note(5, L"언어를 바꾸면 크롬 설정을 실제로 바꿉니다. 처음 쓰는 "
                    L"언어는 크롬이 언어 팩을 내려받는 동안 자막이 늦게 "
                    L"나올 수 있습니다. 메인 바 '번역' 버튼과 같은 "
                    L"켜기/끄기입니다.", y, 36);
            y += 40;
            // 음성인식 자막 생성 (whisper.cpp, stage 5)
            note(5, L"영상 자막 추출: 아래 버튼으로 추출 창을 열면 "
                    L"현재 재생 파일이 선택된 상태로 나옵니다. 파일 "
                    L"처음부터 끝까지 인식하고 음성 언어 기본값은 "
                    L"자동인식입니다 (위 크롬 자막 언어와 별개).",
                 y, 36);
            y += 44;
            {
                // Downloaded models are marked in the list itself.
                static std::wstring modelLabels[kWhisperModelCount];
                std::vector<const wchar_t*> models;
                int modelSel = 0;
                for (int i = 0; i < kWhisperModelCount; i++) {
                    modelLabels[i] = kWhisperModels[i].label;
                    if (WhisperModelDownloaded(kWhisperModels[i]))
                        modelLabels[i] += L" · 다운로드됨";
                    models.push_back(modelLabels[i].c_str());
                    if (g_set.whisperModel == kWhisperModels[i].id)
                        modelSel = i;
                }
                g_ctl.whisperModel = combo(5, L"음성인식 모델:", y, models,
                                           modelSel, SID_WHISPER_MODEL);
                g_ctl.whisperModelInfo = mk(
                    5, L"STATIC",
                    WhisperModelInfoText(kWhisperModels[modelSel]).c_str(),
                    0, IX, y + 36, IW, 34, 0);
            }
            y += 70;
            {
                std::vector<const wchar_t*> wlangs;
                wlangs.push_back(L"자동인식 (기본값)");
                int langSel = 0;
                for (int i = 0; i < kLangCount; i++) {
                    wlangs.push_back(kLangOptions[i].label);
                    if (WhisperLangCode(g_set.whisperLang) ==
                        WhisperLangCode(kLangOptions[i].targetCode) &&
                        g_set.whisperLang != "auto")
                        langSel = i + 1;
                }
                g_ctl.whisperLang = combo(5, L"추출 음성 언어:", y, wlangs,
                                          langSel, SID_WHISPER_LANG);
            }
            y += 34;
            g_ctl.whisperDevice = combo(5, L"추출 장치:", y,
                {L"자동 (GPU 있으면 GPU, 없으면 CPU)",
                 L"GPU (실패하면 CPU로 재시도)", L"CPU만"},
                g_set.whisperDevice == "gpu" ? 1
                    : (g_set.whisperDevice == "cpu" ? 2 : 0),
                SID_WHISPER_DEVICE);
            y += 34;
            g_ctl.whisperAutoTr = check(
                5, L"생성 후 번역 대상 언어로 자동 번역", y,
                g_set.whisperAutoTranslate, SID_WHISPER_AUTO_TR);
            y += 30;
            g_ctl.whisperBtn = button(5, L"영상 자막 추출…", IX, y, 320,
                                      SID_WHISPER_GENERATE);
        }
        // ---- 6/7 파일 연결 ----
        for (int cat = 0; cat < 2; cat++) {
            int tab = 6 + cat;
            group(tab);
            int y = 44;
            note(tab, cat == 0
                ? L"체크하고 확인/적용을 누른 확장자는 EasyPlayer가 "
                  L"기본 프로그램으로 연결됩니다 (Windows 11 방식: "
                  L"Capabilities 등록 + UserChoice 해시). 체크를 풀고 "
                  L"확인/적용하면 연결이 해제됩니다."
                : L"체크하고 확인/적용을 누른 확장자는 EasyPlayer가 "
                  L"기본 프로그램으로 연결됩니다 (Windows 11 방식: "
                  L"Capabilities 등록 + UserChoice 해시). 음악 파일은 "
                  L"재생 화면에 파일명과 곡 정보가 표시됩니다.", y, 56);
            y += 64;
            button(tab, L"전체 선택", IX, y, 130,
                   cat == 0 ? SID_ASSOC_VIDEO_ALL : SID_ASSOC_AUDIO_ALL);
            button(tab, L"전체 해제", IX + 142, y, 130,
                   cat == 0 ? SID_ASSOC_VIDEO_NONE : SID_ASSOC_AUDIO_NONE);
            y += 48;
            const wchar_t* const* exts = cat == 0 ? kVideoExts : kAudioExts;
            int count = cat == 0 ? kVideoExtCount : kAudioExtCount;
            const wchar_t* progId = cat == 0 ? kVideoProgId : kAudioProgId;
            for (int i = 0; i < count; i++) {
                int col = i % 3, row = i / 3;
                HWND c = mk(tab, L"BUTTON", exts[i],
                            BS_AUTOCHECKBOX | WS_TABSTOP,
                            IX + col * 176, y + row * 32, 166, 24,
                            (cat == 0 ? SID_ASSOC_VIDEO_BASE
                                      : SID_ASSOC_AUDIO_BASE) + i);
                // Current registration state from the registry (legacy
                // audio-under-Video entries also count as registered).
                bool on = IsAssocDefault(exts[i], progId) ||
                          IsAssocRegistered(exts[i], progId) ||
                          (cat == 1 &&
                           (IsAssocDefault(exts[i], kVideoProgId) ||
                            IsAssocRegistered(exts[i], kVideoProgId)));
                SendMessageW(c, BM_SETCHECK,
                             on ? BST_CHECKED : BST_UNCHECKED, 0);
                if (cat == 0) g_ctl.assocVideo[i] = c;
                else g_ctl.assocAudio[i] = c;
            }
            button(tab, L"Windows 기본 앱 설정 열기", IX, 364, 260,
                   SID_ASSOC_SETTINGS);
        }
        // ---- 8 스킨·화면 ----
        group(8);
        {
            int y = 44;
            std::vector<const wchar_t*> themeLabels;
            for (int i = 0; i < kThemeCount; i++)
                themeLabels.push_back(kThemes[i].label);
            g_ctl.theme = combo(8, L"테마 (스킨):", y, themeLabels,
                                ThemeIndexFromName(g_set.theme), SID_THEME);
            y += 40;
            std::vector<const wchar_t*> iconLabels;
            for (int i = 0; i < kIconSetCount; i++)
                iconLabels.push_back(kIconSets[i].label);
            g_ctl.iconSet = combo(8, L"아이콘 세트:", y, iconLabels,
                                  IconSetIndexFromName(g_set.iconSet),
                                  SID_ICONSET);
            y += 40;
            note(8, L"테마(색상)와 아이콘 세트는 따로 고를 수 있습니다. "
                    L"고르면 메인 바와 재생목록 창에 바로 미리보기로 "
                    L"적용됩니다. 취소하면 원래대로 돌아가고, "
                    L"확인을 눌러야 저장됩니다. 설정창은 표준 윈도우 "
                    L"모양을 유지합니다.", y, 52);
            y += 64;
            g_ctl.barAutoHide = check(8,
                L"전체화면에서 메뉴바 자동 숨김 (마우스를 움직이면 표시)",
                y, g_set.barAutoHide, SID_BAR_AUTOHIDE);
            y += 32;
            g_ctl.alwaysTop = check(8, L"창 항상 위에 표시", y,
                                    g_set.alwaysOnTop, SID_ALWAYS_TOP);
        }
        // ---- 9 단축키 (v2.0.28: 설정창 안에) ----
        group(9);
        {
            int y = 44;
            note(9, L"바꿀 항목을 고르고 [키 바꾸기]를 누른 뒤 새 키(A-Z)를 "
                    L"누르세요. 확인을 눌러야 적용되고, 취소하면 원래 "
                    L"단축키로 돌아갑니다. F1을 누르면 이 탭이 열립니다.",
                 y, 40);
            y += 46;
            g_ctl.hotkeyList = mk(
                9, L"LISTBOX", L"",
                WS_BORDER | WS_VSCROLL | WS_TABSTOP | LBS_NOTIFY |
                    LBS_NOINTEGRALHEIGHT,
                IX, y, IW, 132, SID_HOTKEY_LIST);
            {
                static int tabs[] = {220};
                SendMessageW(g_ctl.hotkeyList, LB_SETTABSTOPS, 1,
                             (LPARAM)tabs);
            }
            RefreshHotkeyDraftList(g_ctl.hotkeyList);
            y += 142;
            button(9, L"키 바꾸기", IX, y, 140, SID_HOTKEY_CHANGE);
            button(9, L"기본값으로", IX + 152, y, 140, SID_HOTKEY_RESET);
            y += 40;
            g_ctl.hotkeyStatus = mk(
                9, L"STATIC",
                L"Space/방향키/Z/X/Ctrl+U 등은 고정입니다.", 0, IX, y,
                IW, 22, 0);
            y += 30;
            note(9, L"고정 단축키: Space 재생/일시정지 · ←/→ 탐색 · "
                    L"Shift+←/→ 이전/다음 대사 · ,/. 한 프레임 · "
                    L"[/] 배속 · PgUp/PgDn 챕터 · Ctrl+1/2/0 구간 반복 · "
                    L"Z/X 자막 지연 · Shift+Z/X 오디오 지연 · "
                    L"Enter/F11/더블클릭 전체화면 · Esc 전체화면 끄기 · "
                    L"Ctrl+O 파일 열기 · Ctrl+U URL 열기 · 마우스 휠 볼륨 · "
                    L"우클릭 메뉴. 화면 클릭으로는 일시정지되지 않습니다.",
                 y, 92);
        }
        // ---- 10 정보 ----
        group(10);
        {
            int y = 44;
            mk(10, L"STATIC",
               (std::wstring(L"EasyPlayer v") + kAppVersion).c_str(),
               0, IX, y, IW, 24, 0);
            y += 30;
            note(10, L"영상은 네이티브(libmpv)로 변환 없이 재생하고, 음성만 "
                    L"숨겨진 크롬 창에서 재생해 실시간 자막·번역 버블을 "
                    L"받는 미디어 플레이어입니다.", y, 40);
            y += 48;
            HWND lic = mk(10, L"EDIT",
                L"라이선스 고지\r\n"
                L"libmpv와 ffmpeg는 GPL 계열 라이선스로 배포됩니다. "
                L"자세한 내용은 설치 폴더의 LICENSE-mpv.txt와 "
                L"LICENSE-ffmpeg.txt를 확인하세요.\r\n"
                L"음성인식 자막 생성은 whisper.cpp(MIT 라이선스, "
                L"LICENSE-whisper.txt)를 사용합니다.\r\n"
                L"메인 바 아이콘은 Lucide(ISC, Feather 유래는 MIT), "
                L"Tabler(MIT), Fluent(MIT, Microsoft), Phosphor(MIT) "
                L"아이콘 세트를 사용합니다. 고지 전문은 설치 폴더의 "
                L"LICENSE-icons.txt를 확인하세요.\r\n"
                L"실시간 자막·번역은 Google Chrome의 기능입니다.",
                ES_MULTILINE | ES_READONLY | WS_VSCROLL | WS_BORDER,
                IX, y, IW, 118, 0);
            (void)lic;
            y += 134;
            button(10, L"programs 페이지 열기", IX, y, 200, SID_PROGRAMS_LINK);
            button(10, L"라이선스 파일 열기", IX + 212, y, 200,
                   SID_LICENSE_OPEN);
            y += 48;
            g_setUpdateStatus = mk(10, L"STATIC", L"", 0, IX, y, IW, 22, 0);
            y += 30;
            button(10, L"업데이트 확인", IX, y, 150, SID_UPDATE_CHECK);
            g_setUpdateInstall = button(10, L"업데이트", IX + 162, y, 190,
                                        SID_UPDATE_INSTALL);
        }

        UpdateSliderLabels();
        ShowSettingsTab(g_setCurrentTab);
        SetTimer(hwnd, 1, 500, nullptr);
        RefreshSettingsUpdate();
        return 0;
    }
    case WM_TIMER:
        RefreshSettingsUpdate();
        return 0;
    case WM_HSCROLL:
        UpdateSliderLabels();
        if ((HWND)lp == g_ctl.subSize || (HWND)lp == g_ctl.subPos ||
            (HWND)lp == g_ctl.subBackOpacity)
            PreviewSubtitleStyle();
        return 0;
    case WM_APP_CAPTION_DONE: {
        g_captionOpening = false;
        if (g_setCaption) {
            SetWindowTextW(g_setCaption, L"크롬 자막 설정 열기");
            EnableWindow(g_setCaption, TRUE);
        }
        if (!wp)
            SetStatusNote(L"자막 설정 페이지를 열지 못했습니다. 크롬 "
                          L"음성 창이 떠 있는지 확인하고 다시 "
                          L"눌러주세요.");
        return 0;
    }
    case WM_KEYDOWN: {
        // 단축키 tab key capture (v2.0.28).
        if (g_hotkeyCapture >= 0) {
            int action = g_hotkeyCapture;
            g_hotkeyCapture = -1;
            if (wp == VK_ESCAPE) {
                if (g_ctl.hotkeyStatus)
                    SetWindowTextW(g_ctl.hotkeyStatus,
                                   L"키 바꾸기를 취소했습니다");
            } else if (TrySetHotkeyValue(g_hotkeyDraft, action,
                                         (int)wp)) {
                RefreshHotkeyDraftList(g_ctl.hotkeyList);
                if (g_ctl.hotkeyStatus)
                    SetWindowTextW(
                        g_ctl.hotkeyStatus,
                        (std::wstring(HotkeyActionName(action)) + L" = " +
                         std::wstring(1, (wchar_t)wp) +
                         L" (확인을 눌러야 적용됩니다)")
                            .c_str());
            } else if (g_ctl.hotkeyStatus) {
                SetWindowTextW(g_ctl.hotkeyStatus,
                               L"쓸 수 없는 키입니다 (중복이거나 고정 키 "
                               L"Z/X/U)");
            }
            return 0;
        }
        break;
    }
    case WM_MEASUREITEM: {
        auto* mis = (MEASUREITEMSTRUCT*)lp;
        if (mis->CtlID == SID_TABS) {
            mis->itemHeight = (UINT)DpiScale(36, DpiForAnchor(hwnd));
            return TRUE;
        }
        return FALSE;
    }
    case WM_DRAWITEM: {
        auto* dis = (DRAWITEMSTRUCT*)lp;
        if (dis->CtlID != SID_TABS) return FALSE;
        if (dis->itemID == (UINT)-1) {
            FillRect(dis->hDC, &dis->rcItem, DialogBrush());
            return TRUE;
        }
        wchar_t buf[128] = {};
        SendMessageW(g_setTabList, LB_GETTEXT, dis->itemID, (LPARAM)buf);
        int dpi = DpiForAnchor(hwnd);
        HFONT font = MakeUiFont(dpi, 14, FW_NORMAL);
        HFONT semi = MakeUiFont(dpi, 14, FW_SEMIBOLD);
        DrawSettingsTabItem(dis->hDC, dis->rcItem, buf,
                            (dis->itemState & ODS_SELECTED) != 0, dpi,
                            font, semi);
        DeleteObject(font);
        DeleteObject(semi);
        return TRUE;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if ((id == SID_CANCEL || id == IDCANCEL) &&
            g_hotkeyCapture >= 0) {
            // Esc during capture cancels the capture, not the dialog.
            g_hotkeyCapture = -1;
            if (g_ctl.hotkeyStatus)
                SetWindowTextW(g_ctl.hotkeyStatus,
                               L"키 바꾸기를 취소했습니다");
            return 0;
        }
        if (id == SID_TABS && HIWORD(wp) == LBN_SELCHANGE) {
            int sel = (int)SendMessageW(g_setTabList, LB_GETCURSEL, 0, 0);
            if (sel >= 0) ShowSettingsTab(sel);
        } else if (id == SID_WHISPER_MODEL &&
                   HIWORD(wp) == CBN_SELCHANGE) {
            int sel = CtlSel(g_ctl.whisperModel, 0);
            if (g_ctl.whisperModelInfo && sel >= 0 &&
                sel < kWhisperModelCount)
                SetWindowTextW(
                    g_ctl.whisperModelInfo,
                    WhisperModelInfoText(kWhisperModels[sel]).c_str());
        } else if (id == SID_THEME && HIWORD(wp) == CBN_SELCHANGE) {
            int sel = (int)SendMessageW(g_ctl.theme, CB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < kThemeCount)
                ApplyTheme(sel);  // preview only, not saved yet
        } else if (id == SID_ICONSET && HIWORD(wp) == CBN_SELCHANGE) {
            int sel = (int)SendMessageW(g_ctl.iconSet, CB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < kIconSetCount)
                ApplyIconSet(sel);  // preview only, not saved yet
        } else if (id == SID_RECENT_CLEAR) {
            g_clearRecentPending = true;
            if (g_ctl.recentInfo)
                SetWindowTextW(g_ctl.recentInfo,
                               L"최근 파일 0개 (확인 누르면 지워짐)");
        } else if (id == SID_VIDEO_RESET) {
            SendMessageW(g_ctl.aspect, CB_SETCURSEL, 0, 0);
            SendMessageW(g_ctl.rotation, CB_SETCURSEL, 0, 0);
            SendMessageW(g_ctl.bright, TBM_SETPOS, TRUE, 0);
            SendMessageW(g_ctl.contrast, TBM_SETPOS, TRUE, 0);
            SendMessageW(g_ctl.saturation, TBM_SETPOS, TRUE, 0);
            if (g_ctl.gamma) SendMessageW(g_ctl.gamma, TBM_SETPOS, TRUE, 0);
            if (g_ctl.flipH) SendMessageW(g_ctl.flipH, BM_SETCHECK, BST_UNCHECKED, 0);
            if (g_ctl.flipV) SendMessageW(g_ctl.flipV, BM_SETCHECK, BST_UNCHECKED, 0);
            if (g_ctl.deinterlace) SendMessageW(g_ctl.deinterlace, BM_SETCHECK, BST_UNCHECKED, 0);
            if (g_ctl.tone) SendMessageW(g_ctl.tone, CB_SETCURSEL, 0, 0);
            UpdateSliderLabels();
        } else if (id == SID_ASSOC_VIDEO_ALL || id == SID_ASSOC_VIDEO_NONE ||
                   id == SID_ASSOC_AUDIO_ALL || id == SID_ASSOC_AUDIO_NONE) {
            bool on = id == SID_ASSOC_VIDEO_ALL || id == SID_ASSOC_AUDIO_ALL;
            HWND* arr = (id == SID_ASSOC_VIDEO_ALL ||
                         id == SID_ASSOC_VIDEO_NONE)
                            ? g_ctl.assocVideo : g_ctl.assocAudio;
            int count = (arr == g_ctl.assocVideo) ? kVideoExtCount
                                                  : kAudioExtCount;
            for (int i = 0; i < count; i++)
                SendMessageW(arr[i], BM_SETCHECK,
                             on ? BST_CHECKED : BST_UNCHECKED, 0);
        } else if (id == SID_SUB_TRANSLATE) {
            // Action button: use the source language shown now and save
            // it, then translate with this dialog as the modal owner.
            int srcSel = CtlSel(g_ctl.subTrSource, 0);
            g_set.subTranslateSource =
                srcSel <= 0
                    ? "auto"
                    : kLangOptions[std::min(srcSel - 1, kLangCount - 1)]
                          .targetCode;
            g_set.subFileFormat =
                CtlSel(g_ctl.subFormat, 0) == 1 ? "srt" : "smi";
            SaveSettings();
            StartSubtitleTranslation(hwnd);
        } else if (id == SID_WHISPER_GENERATE) {
            // Single entry (v2.0.26): save the whisper choices shown
            // now so the extraction window opens with them, then
            // open that window (playing file preselected).
            int modelSel = CtlSel(g_ctl.whisperModel, 0);
            if (modelSel >= 0 && modelSel < kWhisperModelCount)
                g_set.whisperModel = kWhisperModels[modelSel].id;
            int langSel = CtlSel(g_ctl.whisperLang, 0);
            g_set.whisperLang =
                langSel <= 0
                    ? "auto"
                    : kLangOptions[std::min(langSel - 1, kLangCount - 1)]
                          .targetCode;
            int devSel = CtlSel(g_ctl.whisperDevice, 0);
            g_set.whisperDevice =
                devSel == 1 ? "gpu" : devSel == 2 ? "cpu" : "auto";
            g_set.whisperAutoTranslate = CtlChecked(g_ctl.whisperAutoTr);
            g_set.subFileFormat =
                CtlSel(g_ctl.subFormat, 0) == 1 ? "srt" : "smi";
            SaveSettings();
            OpenWhisperWindow(hwnd);
        } else if (id == SID_CAPTION) {
            OpenCaptionSettingsUi(hwnd);
        } else if (id == SID_PROGRAMS_LINK) {
            ShellExecuteW(hwnd, L"open", L"https://ai-open.kr/programs/",
                          nullptr, nullptr, SW_SHOWNORMAL);
        } else if (id == SID_LICENSE_OPEN) {
            std::wstring path = ExeDir() + L"\\LICENSE-mpv.txt";
            if (FileExists(path))
                ShellExecuteW(hwnd, L"open", path.c_str(), nullptr, nullptr,
                              SW_SHOWNORMAL);
            else
                SetStatusNote(L"라이선스 파일을 찾을 수 없습니다. 설치 "
                              L"폴더의 LICENSE-mpv.txt를 확인하세요.");
        } else if (id == SID_HOTKEY_CHANGE) {
            int sel = g_ctl.hotkeyList
                          ? (int)SendMessageW(g_ctl.hotkeyList,
                                              LB_GETCURSEL, 0, 0)
                          : -1;
            if (sel >= 0 && sel < 5) {
                g_hotkeyCapture = sel;
                if (g_ctl.hotkeyStatus)
                    SetWindowTextW(
                        g_ctl.hotkeyStatus,
                        (std::wstring(HotkeyActionName(sel)) +
                         L": 새 키를 눌러주세요 (A-Z, Esc 취소)")
                            .c_str());
                SetFocus(hwnd);  // next letter key goes to WM_KEYDOWN
            }
        } else if (id == SID_HOTKEY_RESET) {
            g_hotkeyDraft[0] = 'M'; g_hotkeyDraft[1] = 'T';
            g_hotkeyDraft[2] = 'B'; g_hotkeyDraft[3] = 'F';
            g_hotkeyDraft[4] = 'O';
            g_hotkeyCapture = -1;
            RefreshHotkeyDraftList(g_ctl.hotkeyList);
            if (g_ctl.hotkeyStatus)
                SetWindowTextW(g_ctl.hotkeyStatus,
                               L"기본값으로 되돌렸습니다 (확인을 눌러야 "
                               L"적용됩니다)");
        } else if (id == SID_UPDATE_CHECK) {
            StartUpdateCheck();
        } else if (id == SID_UPDATE_INSTALL) {
            StartUpdateInstall();
        } else if (id == SID_SUB_BACK_ON ||
                   (id == SID_SUB_COLOR && HIWORD(wp) == CBN_SELCHANGE) ||
                   (id == SID_SUB_BACK_COLOR &&
                    HIWORD(wp) == CBN_SELCHANGE)) {
            PreviewSubtitleStyle();
        } else if (id == SID_ASSOC_SETTINGS) {
            // Windows 11 default-apps page for EasyPlayer
            // (easyzip/easypic deep link). Capabilities for the
            // extensions checked right now are written first so
            // the app shows up there; defaults (UserChoice) are
            // only changed by 확인/적용 or by the user on that page.
            bool videoChecked[18] = {};
            bool audioChecked[10] = {};
            for (int i = 0; i < kVideoExtCount; i++)
                videoChecked[i] = CtlChecked(g_ctl.assocVideo[i]);
            for (int i = 0; i < kAudioExtCount; i++)
                audioChecked[i] = CtlChecked(g_ctl.assocAudio[i]);
            RegisterAssocCapabilities(videoChecked, audioChecked);
            HINSTANCE r = ShellExecuteW(
                hwnd, L"open",
                L"ms-settings:defaultapps?registeredAppUser=EasyPlayer",
                nullptr, nullptr, SW_SHOWNORMAL);
            if ((INT_PTR)r <= 32)
                ShellExecuteW(hwnd, L"open", L"ms-settings:defaultapps",
                              nullptr, nullptr, SW_SHOWNORMAL);
        } else if (id == SID_APPLY) {
            // 적용: same apply path as 확인, window stays open.
            Settings draft;
            bool videoChecked[18] = {};
            bool audioChecked[10] = {};
            CollectSettingsDraft(draft, videoChecked, audioChecked);
            ApplySettingsDraft(draft, videoChecked, audioChecked,
                               g_clearRecentPending);
            g_clearRecentPending = false;
            g_setDraft = g_set;  // cancel now reverts to applied
            InitHotkeyDraft();
            for (int i = 0; i < kVideoExtCount; i++)
                SendMessageW(g_ctl.assocVideo[i], BM_SETCHECK,
                             (IsAssocDefault(kVideoExts[i], kVideoProgId) ||
                              IsAssocRegistered(kVideoExts[i], kVideoProgId))
                                 ? BST_CHECKED : BST_UNCHECKED, 0);
            for (int i = 0; i < kAudioExtCount; i++)
                SendMessageW(g_ctl.assocAudio[i], BM_SETCHECK,
                             (IsAssocDefault(kAudioExts[i], kAudioProgId) ||
                              IsAssocRegistered(kAudioExts[i], kAudioProgId))
                                 ? BST_CHECKED : BST_UNCHECKED, 0);
            SetStatusNote(L"설정을 적용했습니다");
            // 적용 keeps the window open AND in front of the main
            // window (v2.0.37): applying must never bury it.
            RaiseSettingsWindow(hwnd);
        } else if (id == SID_OK || id == IDOK) {
            Settings draft;
            bool videoChecked[18] = {};
            bool audioChecked[10] = {};
            CollectSettingsDraft(draft, videoChecked, audioChecked);
            ApplySettingsDraft(draft, videoChecked, audioChecked,
                               g_clearRecentPending);
            DestroyWindow(hwnd);
        } else if (id == SID_CANCEL || id == IDCANCEL) {
            ApplyTheme(ThemeIndexFromName(g_setDraft.theme));  // undo preview
            ApplyIconSet(IconSetIndexFromName(g_setDraft.iconSet));
            ApplyMpvSettings();  // undo subtitle style preview
            DestroyWindow(hwnd);
        }
        return 0;
    }
    case WM_CLOSE:
        ApplyTheme(ThemeIndexFromName(g_setDraft.theme));  // undo preview
        ApplyIconSet(IconSetIndexFromName(g_setDraft.iconSet));
        ApplyMpvSettings();  // undo subtitle style preview
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        g_hotkeyCapture = -1;
        g_settingsOpen = false;
        g_settingsWnd = nullptr;
        g_setTabList = nullptr;
        g_setTabControls.clear();
        g_ctl = SetCtls();
        g_setCaption = g_setUpdateStatus = g_setUpdateInstall = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void RegisterSettingsClass(HINSTANCE inst) {
    static bool registered = false;
    if (registered) return;
    registered = true;
    WNDCLASSW sc{};
    sc.lpfnWndProc = SettingsProc;
    sc.hInstance = inst;
    sc.lpszClassName = L"EasyPlayerSettings";
    sc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    sc.hbrBackground = DialogBrush();
    sc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassW(&sc);
}
static HWND CreateSettingsWindow(HWND owner, int initialTab, bool show) {
    HINSTANCE inst = owner
        ? (HINSTANCE)GetWindowLongPtrW(owner, GWLP_HINSTANCE)
        : GetModuleHandleW(nullptr);
    RegisterSettingsClass(inst);
    g_setCurrentTab = std::clamp(initialTab, 0, kSettingsTabCount - 1);
    // Client 784x568 at 96 DPI (controls end at 768x552); outer size
    // and DPI scaling are handled by CreateClientDialog/SettingsProc.
    HWND dlg = CreateClientDialog(L"EasyPlayerSettings",
                                  L"EasyPlayer 설정", 784, 568, owner,
                                  inst, nullptr, WS_MINIMIZEBOX, true);
    if (dlg && show) {
        ShowWindow(dlg, SW_SHOW);
        UpdateWindow(dlg);
    }
    return dlg;
}
static void OpenSettingsDialog(int initialTab) {
    if (!g_main) return;
    if (g_settingsOpen && g_settingsWnd && IsWindow(g_settingsWnd)) {
        // Already open (modeless): bring it forward, switch tab.
        ShowModelessWindow(g_settingsWnd);
        RaiseSettingsWindow(g_settingsWnd);
        ShowSettingsTab(std::clamp(initialTab, 0, kSettingsTabCount - 1));
        return;
    }
    // Modeless (v2.0.18): never disable the main window, never run a
    // nested loop. Playback/seek/file-open keep working while the
    // settings window is open, and extraction started from here runs
    // in the background without locking the player. 확인 applies,
    // 취소/X discards (theme preview reverts) as before.
    HWND dlg = CreateSettingsWindow(g_main, initialTab, false);
    if (!dlg) return;
    g_settingsOpen = true;
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);
    RaiseSettingsWindow(dlg);  // in front even if main is topmost
    if (g_setTabList) SetFocus(g_setTabList);
}
// ---------- tray + crash recovery (v2.0.16) ----------
#define WM_APP_TRAY (WM_APP + 11)
static bool g_trayIconShown = false;
static bool AddTrayIcon() {
    if (g_selfTest || !g_main || g_trayIconShown) return g_trayIconShown;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_main;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    wcscpy_s(nid.szTip, L"EasyPlayer (눌러서 열기)");
    g_trayIconShown = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    return g_trayIconShown;
}
static void RemoveTrayIcon() {
    if (!g_trayIconShown || !g_main) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_main;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_trayIconShown = false;
}
static void RestoreFromTray() {
    RemoveTrayIcon();
    if (!g_main) return;
    ShowWindow(g_main, SW_RESTORE);
    SetForegroundWindow(g_main);
    SetFocus(g_main);
}
// Running flag: created at startup, deleted on clean exit. If it is
// still there at the next start, the previous run ended abnormally.
static std::wstring RunningFlagPath() {
    return AppDataDir() + L"\\running.flag";
}
static bool WasRunningFlag(const std::wstring& path) {
    return FileExists(path);
}
static void MarkRunningFlag(const std::wstring& path) {
    SHCreateDirectoryExW(nullptr, AppDataDir().c_str(), nullptr);
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
}
static void ClearRunningFlag(const std::wstring& path) {
    DeleteFileW(path.c_str());
}
static bool g_prevCrash = false;

// ---------- main window ----------
// SetWindowText only when the text actually changed: RefreshUi runs
// every 500ms and unconditional sets repaint controls forever
// (v2.0.19 performance pass).
static void SetTextIfChanged(HWND hwnd, const wchar_t* text) {
    if (!hwnd) return;
    wchar_t cur[512];
    int n = GetWindowTextW(hwnd, cur, 512);
    if (n >= 0 && wcscmp(cur, text) == 0) return;
    SetWindowTextW(hwnd, text);
}
static void RefreshUi() {
    double pos = g_mpv.GetDouble("time-pos", 0);
    double dur = g_mpv.GetDouble("duration", 0);
    bool paused = g_mpv.GetFlag("pause", false);
    if (g_btnPlay) SetTextIfChanged(g_btnPlay, paused ? L"▶" : L"⏸");
    if (g_btnSpeed) {
        wchar_t b[32];
        swprintf(b, 32, L"%.2gx", g_rate);
        SetTextIfChanged(g_btnSpeed, b);
    }
    if (g_btnCc) {
        // CC state is visible: bracketed when on.
        SetTextIfChanged(g_btnCc, g_set.ccOn ? L"[CC]" : L"CC");
    }
    if (g_btnMute) SetTextIfChanged(g_btnMute, g_set.muted ? L"🔇" : L"🔊");
    {
        // Toggle accent colors follow state; repaint the bar only
        // when a toggle actually flipped (was: every 500ms).
        static int lastSig = -1;
        int sig = (g_set.captionOn ? 1 : 0) | (g_set.ccOn ? 2 : 0) |
                  ((g_playlistWnd && IsWindowVisible(g_playlistWnd)) ? 4 : 0) | (g_set.muted ? 8 : 0) |
                  ((int)std::hash<std::string>{}(g_set.theme) << 4) | (paused ? 128 : 0);
        if (sig != lastSig) {
            lastSig = sig;
            InvalidateBarButtons();
        }
    }
    if (g_time) {
        std::string t = FmtTime(pos) + " / " + FmtTime(dur);
        SetTextIfChanged(g_time, Utf8ToWide(t).c_str());
    }
    if (g_seek && !g_seekDragging && dur > 0) {
        long want = (long)(pos / dur * 1000.0);
        if (SendMessageW(g_seek, TBM_GETPOS, 0, 0) != want)
            SendMessageW(g_seek, TBM_SETPOS, TRUE, (LPARAM)want);
    }
    if (g_vol) {
        long want = (long)(g_set.volume * 100);
        if (SendMessageW(g_vol, TBM_GETPOS, 0, 0) != want)
            SendMessageW(g_vol, TBM_SETPOS, TRUE, (LPARAM)want);
    }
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
            if (g_abA >= 0 && g_abB > g_abA)
                s += L" / 구간 반복 " + ClockText(g_abA) + L"~" + ClockText(g_abB);
            else if (g_abA >= 0)
                s += L" / 구간 반복 A " + ClockText(g_abA);
            s += L" / 플레이어 소리";
            if (!cvis.empty() && cvis != "visible")
                s += L" / 크롬 창 " + Utf8ToWide(cvis);
            if (!cerr.empty()) s += L" / " + Utf8ToWide(cerr);
        }
        if (!g_statusNote.empty() && NowMs() - g_statusNoteMs < 8000)
            s += L" / " + g_statusNote;
        SetTextIfChanged(g_status, s.c_str());
    }
    if (g_musicLabel) {
        std::wstring file;
        bool hasFile;
        { std::lock_guard<std::mutex> lk(g_st.mu); file = g_st.file; hasFile = g_st.hasFile; }
        bool music = hasFile && IsAudioFile(file);
        if (!music && hasFile && !g_tracks.empty()) {
            bool hasVideo = false;
            for (auto& t : g_tracks) if (t.type == "video") hasVideo = true;
            music = !hasVideo;
        }
        if (music) {
            std::wstring text = L"♪ " + BaseName(file);
            std::string title = g_mpv.GetString("metadata/by-key/title");
            std::string artist = g_mpv.GetString("metadata/by-key/artist");
            std::string album = g_mpv.GetString("metadata/by-key/album");
            std::wstring meta;
            if (!artist.empty()) meta += Utf8ToWide(artist);
            if (!title.empty()) {
                if (!meta.empty()) meta += L" - ";
                meta += Utf8ToWide(title);
            }
            if (!album.empty()) {
                if (!meta.empty()) meta += L"  ·  ";
                meta += Utf8ToWide(album);
            }
            if (!meta.empty()) text += L"\n" + meta;
            SetTextIfChanged(g_musicLabel, text.c_str());
        }
        bool vis = IsWindowVisible(g_musicLabel) != FALSE;
        if (vis != music) ShowWindow(g_musicLabel, music ? SW_SHOW : SW_HIDE);
    }
    {
        // Layout moves every control; only needed when the update
        // button appears/disappears (was: every 500ms).
        static bool lastUpd = false;
        bool upd = UpdateButtonVisible();
        if (upd != lastUpd) {
            lastUpd = upd;
            Layout();
        }
    }
}

// Mouse handling over the video area. mpv renders into a child window
// of g_video, so that child (and g_video itself) are subclassed.
// Clicks never pause; drag moves the window; double-click toggles
// fullscreen; right-click opens the program menu; wheel is volume.
static std::map<HWND, WNDPROC> g_subclassed;
// Mouse gestures (v2.0.22): right-button drag on the video area.
// A plain right-click still opens the menu; only a drag past the
// threshold becomes a gesture, so nothing existing changes.
//   ←/→ seek by skipSec, ↑/↓ volume. Toggle in 영상 menu.
static POINT g_rDownPt{};
static bool g_rDown = false;
static bool HandleRightDragGesture(POINT up) {
    if (!g_rDown) return false;
    g_rDown = false;
    if (!g_set.mouseGesture) return false;
    int dx = up.x - g_rDownPt.x, dy = up.y - g_rDownPt.y;
    if (std::abs(dx) < 48 && std::abs(dy) < 48) return false;
    if (std::abs(dx) >= std::abs(dy)) {
        SeekRel(dx > 0 ? g_set.skipSec : -g_set.skipSec);
        SetStatusNote(dx > 0 ? L"제스처 → 앞으로" : L"제스처 ← 뒤로");
    } else {
        g_set.volume = std::clamp(
            g_set.volume + (dy < 0 ? 0.1 : -0.1), 0.0, 1.0);
        if (g_set.volume > 0) g_set.muted = false;
        SaveSettings();
        ApplyVolume();
        SetStatusNote(dy < 0 ? L"제스처 ↑ 볼륨 +" : L"제스처 ↓ 볼륨 -");
    }
    RefreshUi();
    return true;
}
static POINT g_dragStart{};      // cursor (screen) at press
static POINT g_dragWinStart{};   // main window origin at press
static bool g_dragDown = false;
static bool g_dragMoved = false;
static bool g_pendingDblClick = false;  // 2nd press, not yet dragged
static long long g_lastClickMs = 0;
static POINT g_lastClickPt{};
// Video-area left button (v2.0.27 rework, user: "영상화면을 누르고
// 마우스드래그하면 화면이 이동해야지"):
//  - Press raises the main window (clicking the video brings it in
//    front of the subtitle editor) and never pauses.
//  - Drag past 5px moves the window ourselves with mouse capture
//    (the old ReleaseCapture + WM_NCLBUTTONDOWN/HTCAPTION hand-off
//    could silently not start the move loop, and the instant
//    double-click check turned a quick press-after-click into a
//    fullscreen toggle instead of a drag).
//  - Double-click still toggles fullscreen, but only on release
//    without dragging, so press-drag right after a click drags.
//  - Fullscreen/maximized: no move. Coordinates come from the
//    message (client -> screen), not GetCursorPos, so the path is
//    exact and selftestable.
static POINT VideoMsgScreenPt(HWND hwnd, LPARAM lp) {
    POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    ClientToScreen(hwnd, &pt);
    return pt;
}
static void VideoPressBegin(HWND hwnd, LPARAM lp, bool dblCandidate) {
    // Clicking the video raises it in front of the subtitle editor
    // (user rule, v2.0.27): explicit z-order raise, not just focus.
    bool mainTopmost =
        (GetWindowLongPtrW(g_main, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    SetWindowPos(g_main, mainTopmost ? HWND_TOPMOST : HWND_TOP, 0, 0, 0,
                 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (GetForegroundWindow() != g_main) SetForegroundWindow(g_main);
    BringWindowToTop(g_main);
    SetFocus(g_main);
    POINT pt = VideoMsgScreenPt(hwnd, lp);
    long long now = NowMs();
    g_pendingDblClick =
        dblCandidate && now - g_lastClickMs < 400 &&
        std::abs(pt.x - g_lastClickPt.x) <= 8 &&
        std::abs(pt.y - g_lastClickPt.y) <= 8;
    if (g_pendingDblClick) {
        g_lastClickMs = 0;
    } else {
        g_lastClickMs = now;
        g_lastClickPt = pt;
    }
    g_dragDown = true;
    g_dragMoved = false;
    g_dragStart = pt;
    RECT wr{};
    GetWindowRect(g_main, &wr);
    g_dragWinStart = {wr.left, wr.top};
    SetCapture(hwnd);
}
static LRESULT CALLBACK VideoProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC orig = nullptr;
    auto it = g_subclassed.find(hwnd);
    if (it != g_subclassed.end()) orig = it->second;
    switch (msg) {
    case WM_MOUSEMOVE: {
        if (g_dragDown && (wp & MK_LBUTTON)) {
            POINT pt = VideoMsgScreenPt(hwnd, lp);
            int dx = pt.x - g_dragStart.x;
            int dy = pt.y - g_dragStart.y;
            if (!g_dragMoved && (std::abs(dx) > 5 || std::abs(dy) > 5) &&
                !g_fullscreen && !IsZoomed(g_main)) {
                g_dragMoved = true;
                g_pendingDblClick = false;  // it is a drag, not a dblclick
            }
            if (g_dragMoved) {
                SetWindowPos(g_main, nullptr, g_dragWinStart.x + dx,
                             g_dragWinStart.y + dy, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                return 0;
            }
            if (g_dragDown) return 0;
        }
        return SendMessageW(g_main, WM_MOUSEMOVE, wp, lp);
    }
    case WM_MOUSEWHEEL:
        return SendMessageW(g_main, WM_MOUSEWHEEL, wp, lp);
    case WM_LBUTTONDOWN:
        VideoPressBegin(hwnd, lp, true);
        return 0;
    case WM_LBUTTONDBLCLK:
        // Class has CS_DBLCLKS: this replaces the second press.
        g_lastClickMs = NowMs();
        g_lastClickPt = VideoMsgScreenPt(hwnd, lp);
        VideoPressBegin(hwnd, lp, true);
        return 0;
    case WM_LBUTTONUP: {
        bool wasDbl = g_pendingDblClick && !g_dragMoved;
        g_dragDown = false;
        g_dragMoved = false;
        g_pendingDblClick = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        if (wasDbl) PostMessageW(g_main, WM_COMMAND, ID_FULL, 0);
        return 0;
    }
    case WM_CAPTURECHANGED:
        if ((HWND)lp != hwnd) {
            g_dragDown = false;
            g_dragMoved = false;
            g_pendingDblClick = false;
        }
        return 0;
    case WM_RBUTTONUP: {
        POINT pt;
        GetCursorPos(&pt);
        if (!HandleRightDragGesture(pt))
            PostMessageW(g_main, WM_APP_CONTEXT, 0, MAKELPARAM(pt.x, pt.y));
        return 0;
    }
    case WM_RBUTTONDOWN:
        SetFocus(g_main);
        GetCursorPos(&g_rDownPt);
        g_rDown = true;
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
        if (c == g_restoreOverlay) return TRUE;  // v2.0.33 overlay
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

// Seek/volume slider subclass (v2.0.25; ghost fix + hover v2.0.27).
// Interaction (click/drag/keyboard) still goes to the stock
// trackbar; painting is ours (DrawSliderBar). The stock control
// invalidates only its own (smaller) thumb rects on position
// changes, which left our larger thumb behind as a ghost
// (user: "슬라이더는 이동하면 잔상이 남네") -- so every message that
// can move the thumb invalidates the WHOLE control, and painting is
// double-buffered over the whole client rect.
static HWND g_sliderHover = nullptr;
static HWND g_sliderDrag = nullptr;  // slider being click/dragged
static int g_sliderFullInvalidations = 0;  // selftest instrumentation
static HWND g_hoverBtn = nullptr;
static LRESULT CALLBACK SliderProc(HWND hwnd, UINT msg, WPARAM wp,
                                   LPARAM lp) {
    WNDPROC orig = nullptr;
    auto it = g_subclassed.find(hwnd);
    if (it != g_subclassed.end()) orig = it->second;
    auto forward = [&]() {
        return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp)
                    : DefWindowProcW(hwnd, msg, wp, lp);
    };
    // Click/drag position -> value over the drawn travel range,
    // then notify the parent exactly like the stock control would.
    auto applyAtX = [&](int x, int notifyCode) {
        RECT rc, channel{}, thumb{};
        GetClientRect(hwnd, &rc);
        SendMessageW(hwnd, TBM_GETCHANNELRECT, 0, (LPARAM)&channel);
        SendMessageW(hwnd, TBM_GETTHUMBRECT, 0, (LPARAM)&thumb);
        int travelL = 0, travelR = 0;
        SliderTravel(rc, channel, thumb, g_dpi, travelL, travelR);
        double frac = SliderFracFromX(x, travelL, travelR);
        long lo = (long)SendMessageW(hwnd, TBM_GETRANGEMIN, 0, 0);
        long hi = (long)SendMessageW(hwnd, TBM_GETRANGEMAX, 0, 0);
        long pos = lo + (long)llround(frac * (hi - lo));
        SendMessageW(hwnd, TBM_SETPOS, TRUE, (LPARAM)pos);
        HWND parent = GetParent(hwnd);
        if (parent)
            SendMessageW(parent, WM_HSCROLL,
                         MAKEWPARAM(notifyCode, (WORD)pos),
                         (LPARAM)hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    };
    switch (msg) {
    case WM_ERASEBKGND: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect((HDC)wp, &rc, BarBrush());
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc, channel{}, thumb{};
        GetClientRect(hwnd, &rc);
        SendMessageW(hwnd, TBM_GETCHANNELRECT, 0, (LPARAM)&channel);
        SendMessageW(hwnd, TBM_GETTHUMBRECT, 0, (LPARAM)&thumb);
        long lo = (long)SendMessageW(hwnd, TBM_GETRANGEMIN, 0, 0);
        long hi = (long)SendMessageW(hwnd, TBM_GETRANGEMAX, 0, 0);
        long pos = (long)SendMessageW(hwnd, TBM_GETPOS, 0, 0);
        double frac = hi > lo ? (double)(pos - lo) / (hi - lo) : 0;
        // Double-buffer the whole client rect; unclip so a partial
        // update region from the stock control cannot leave the old
        // thumb/fill behind outside it.
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(
            dc, std::max(1L, rc.right - rc.left),
            std::max(1L, rc.bottom - rc.top));
        HGDIOBJ oldBmp = SelectObject(mem, bmp);
        DrawSliderBar(mem, rc, channel, thumb, frac, Theme(), g_dpi,
                      hwnd == g_seek, GetFocus() == hwnd,
                      g_sliderHover == hwnd);
        SelectClipRgn(dc, nullptr);
        BitBlt(dc, rc.left, rc.top, rc.right - rc.left,
               rc.bottom - rc.top, mem, rc.left, rc.top, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (g_sliderHover != hwnd) {
            g_sliderHover = hwnd;
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (g_sliderDrag == hwnd && (wp & MK_LBUTTON)) {
            // Drag follows the pointer exactly (seek lands on
            // release; volume applies live via TB_THUMBTRACK).
            applyAtX(GET_X_LPARAM(lp), TB_THUMBTRACK);
            return 0;
        }
        return forward();
    }
    case WM_MOUSELEAVE:
        if (g_sliderHover == hwnd) g_sliderHover = nullptr;
        InvalidateRect(hwnd, nullptr, FALSE);
        return forward();
    case WM_LBUTTONDOWN:
        // Jump straight to the clicked position (the stock control
        // only page-jumps toward it). Seek applies at once
        // (TB_THUMBPOSITION); volume applies live (TB_THUMBTRACK).
        SetFocus(hwnd);
        g_sliderDrag = hwnd;
        if (hwnd == g_seek) g_seekDragging = true;
        SetCapture(hwnd);
        applyAtX(GET_X_LPARAM(lp),
                 hwnd == g_seek ? TB_THUMBPOSITION : TB_THUMBTRACK);
        return 0;
    case WM_LBUTTONUP:
        if (g_sliderDrag == hwnd) {
            g_sliderDrag = nullptr;
            if (hwnd == g_seek) g_seekDragging = false;
            applyAtX(GET_X_LPARAM(lp), TB_ENDTRACK);
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        return forward();
    case WM_CAPTURECHANGED:
        if (g_sliderDrag == hwnd && (HWND)lp != hwnd) {
            g_sliderDrag = nullptr;
            if (hwnd == g_seek) g_seekDragging = false;
            HWND parent = GetParent(hwnd);
            long pos = (long)SendMessageW(hwnd, TBM_GETPOS, 0, 0);
            if (parent)
                SendMessageW(parent, WM_HSCROLL,
                             MAKEWPARAM(TB_ENDTRACK, (WORD)pos),
                             (LPARAM)hwnd);
        }
        return forward();
    case WM_KEYDOWN:
    case TBM_SETPOS:
    case TBM_SETRANGE: {
        LRESULT r = forward();
        // Whole-control repaint: old thumb + old fill fully erased,
        // during drags and automatic playback progress alike.
        InvalidateRect(hwnd, nullptr, FALSE);
        g_sliderFullInvalidations++;
        return r;
    }
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        InvalidateRect(hwnd, nullptr, FALSE);
        return forward();
    }
    return forward();
}
// Main-bar button hover tracking (v2.0.27): owner-drawn buttons get
// a hover pill in WM_DRAWITEM; this subclass only tracks which
// button the mouse is over.
static LRESULT CALLBACK BarButtonProc(HWND hwnd, UINT msg, WPARAM wp,
                                      LPARAM lp) {
    WNDPROC orig = nullptr;
    auto it = g_subclassed.find(hwnd);
    if (it != g_subclassed.end()) orig = it->second;
    if (msg == WM_MOUSEMOVE && g_hoverBtn != hwnd) {
        if (g_hoverBtn) InvalidateRect(g_hoverBtn, nullptr, FALSE);
        g_hoverBtn = hwnd;
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_MOUSELEAVE && g_hoverBtn == hwnd) {
        g_hoverBtn = nullptr;
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp)
                : DefWindowProcW(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK MainProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_main = hwnd;
        g_dpi = DpiForAnchor(hwnd);
        HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);
        g_font = MakeUiFont(g_dpi, 14, FW_NORMAL);
        g_fontSemi = MakeUiFont(g_dpi, 14, FW_SEMIBOLD);
        g_fontSmall = MakeUiFont(g_dpi, 13, FW_NORMAL);
        g_iconFont = CreateFontW(-DpiScale(16, g_dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH, L"Segoe UI Symbol");
        ApplyThemeChrome(hwnd);
        DisableDwmTransitions(hwnd);  // maximize/restore fit at once
        g_video = CreateWindowExW(0, L"STATIC", L"",
                                  WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN |
                                      WS_CLIPSIBLINGS | SS_BLACKRECT |
                                      SS_NOTIFY,
                                  0, 0, 100, 100, hwnd, nullptr, inst, nullptr);
        EnsureBarBgClass(inst);
        g_barBg = CreateWindowExW(0, L"EasyPlayerBarBg", L"",
                                  WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 10, 10,
                                  hwnd, nullptr, inst, nullptr);
        g_tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                                    WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                    0, 0, 0, 0, hwnd, nullptr, inst,
                                    nullptr);
        SendMessageW(g_tooltip, TTM_SETMAXTIPWIDTH, 0,
                     DpiScale(340, g_dpi));
        {
            RECT m{DpiScale(8, g_dpi), DpiScale(4, g_dpi),
                   DpiScale(8, g_dpi), DpiScale(4, g_dpi)};
            SendMessageW(g_tooltip, TTM_SETMARGIN, 0, (LPARAM)&m);
        }
        if (g_font) SendMessageW(g_tooltip, WM_SETFONT, (WPARAM)g_font, TRUE);
        auto mkBtn = [&](int id, const wchar_t* text, const wchar_t* tip,
                         bool icon = true, DWORD extraStyle = 0) {
            // Owner-drawn so the skin theme colors every main-bar
            // button (icon/text/border), not just the caption toggle.
            HWND b = CreateWindowExW(0, L"BUTTON", text,
                                     WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | extraStyle,
                                     0, 0, 10, 10, hwnd, (HMENU)(intptr_t)id, inst, nullptr);
            SendMessageW(b, WM_SETFONT, (WPARAM)(icon ? g_iconFont : g_fontSemi), TRUE);
            AddTooltip(b, tip);
            g_subclassed[b] = (WNDPROC)SetWindowLongPtrW(
                b, GWLP_WNDPROC, (LONG_PTR)BarButtonProc);
            return b;
        };
        mkBtn(ID_OPEN, L"파일 열기", L"파일 열기 (O)");
        g_btnPlay = mkBtn(ID_PLAY, L"▶", L"재생/일시정지 (Space)");
        mkBtn(ID_BACK, L"뒤로 스킵", L"뒤로 스킵 (←)");
        mkBtn(ID_FWD, L"앞으로 스킵", L"앞으로 스킵 (→)");
        g_btnSpeed = mkBtn(ID_SPEED, L"1.0x", L"재생 속도", false);
        mkBtn(ID_AUDIO, L"오디오 트랙", L"오디오 트랙");
        g_btnCc = mkBtn(ID_CC, L"CC", L"내장 자막 (CC)", false);
        mkBtn(ID_PLAYLIST, L"재생목록", L"재생목록");
        g_btnMute = mkBtn(ID_MUTE, L"음소거", L"음소거");
        g_btnUpdate = mkBtn(ID_UPDATE, L"업데이트", L"새 버전 있음 — 업데이트");
        ShowWindow(g_btnUpdate, SW_HIDE);
        // Chrome live caption on/off. Accent color = on, muted = off.
        // (CC next to it is the embedded subtitle track, a different thing.)
        g_btnCaption = mkBtn(ID_CAPTION_TOGGLE, L"번역", L"크롬 자막 켜기/끄기",
                             false);
        mkBtn(ID_FULL, L"전체화면", L"전체화면 (Enter/F)");
        mkBtn(ID_SETTINGS, L"설정", L"설정");
        g_seek = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ,
                                 0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_SEEK, inst, nullptr);
        SendMessageW(g_seek, TBM_SETRANGE, TRUE, MAKELPARAM(0, 1000));
        g_vol = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ,
                                0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_VOL, inst, nullptr);
        SendMessageW(g_vol, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        // Subclassed so the slider background follows the theme
        // (the stock trackbar caches its first background).
        g_subclassed[g_seek] = (WNDPROC)SetWindowLongPtrW(
            g_seek, GWLP_WNDPROC, (LONG_PTR)SliderProc);
        g_subclassed[g_vol] = (WNDPROC)SetWindowLongPtrW(
            g_vol, GWLP_WNDPROC, (LONG_PTR)SliderProc);
        SendMessageW(g_vol, TBM_SETPOS, TRUE, (LPARAM)(g_set.volume * 100));
        AddTooltip(g_vol, L"볼륨 (마우스 휠)");
        g_time = CreateWindowExW(0, L"STATIC", L"0:00 / 0:00", WS_CHILD | WS_VISIBLE | SS_RIGHT,
                                 0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_TIME, inst, nullptr);
        g_status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_ENDELLIPSIS,
                                   0, 0, 10, 10, hwnd, (HMENU)(intptr_t)ID_STATUS, inst, nullptr);
        SendMessageW(g_time, WM_SETFONT, (WPARAM)g_fontSemi, TRUE);
        SendMessageW(g_status, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);
        g_musicLabel = CreateWindowExW(0, L"STATIC", L"",
            WS_CHILD | SS_CENTER, 0, 0, 10, 10, hwnd,
            (HMENU)(intptr_t)ID_MUSIC, inst, nullptr);
        SendMessageW(g_musicLabel, WM_SETFONT, (WPARAM)g_font, TRUE);
        DragAcceptFiles(hwnd, TRUE);
        SetTimer(hwnd, 1, 500, nullptr);
        Layout();
        return 0;
    }
    case WM_DPICHANGED: {
        g_dpi = HIWORD(wp) ? HIWORD(wp) : 96;
        HFONT oldFont = g_font, oldIcon = g_iconFont;
        HFONT oldSemi = g_fontSemi, oldSmall = g_fontSmall;
        g_font = MakeUiFont(g_dpi, 14, FW_NORMAL);
        g_fontSemi = MakeUiFont(g_dpi, 14, FW_SEMIBOLD);
        g_fontSmall = MakeUiFont(g_dpi, 13, FW_NORMAL);
        g_iconFont = CreateFontW(-DpiScale(16, g_dpi), 0, 0, 0, FW_NORMAL,
                                 FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH,
                                 L"Segoe UI Symbol");
        // Re-font bar controls (icon buttons keep the icon font).
        int iconIds[] = {ID_OPEN, ID_PLAY, ID_BACK, ID_FWD, ID_AUDIO,
                         ID_PLAYLIST, ID_MUTE, ID_UPDATE, ID_FULL,
                         ID_SETTINGS};
        for (int id : iconIds) {
            HWND c = GetDlgItem(hwnd, id);
            if (c) SendMessageW(c, WM_SETFONT, (WPARAM)g_iconFont, TRUE);
        }
        int semiIds[] = {ID_SPEED, ID_CC, ID_CAPTION_TOGGLE, ID_TIME};
        for (int id : semiIds) {
            HWND c = GetDlgItem(hwnd, id);
            if (c) SendMessageW(c, WM_SETFONT, (WPARAM)g_fontSemi, TRUE);
        }
        if (g_status)
            SendMessageW(g_status, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);
        if (g_musicLabel)
            SendMessageW(g_musicLabel, WM_SETFONT, (WPARAM)g_font, TRUE);
        if (g_playlistList)
            SendMessageW(g_playlistList, WM_SETFONT, (WPARAM)g_font, TRUE);
        if (oldFont) DeleteObject(oldFont);
        if (oldIcon) DeleteObject(oldIcon);
        if (oldSemi) DeleteObject(oldSemi);
        if (oldSmall) DeleteObject(oldSmall);
        RECT* sug = (RECT*)lp;
        if (sug && !g_fullscreen)
            SetWindowPos(hwnd, nullptr, sug->left, sug->top,
                         sug->right - sug->left, sug->bottom - sug->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
        return 0;
    }
    case WM_SIZE: {
        Layout();
        // v2.0.33: maximized -> restored transition. Show the
        // pre-grabbed frame at the final video rect until mpv
        // presents at the restored size (see overlay section).
        bool zoomed = IsZoomed(hwnd);
        if (wp != SIZE_MINIMIZED && !IsIconic(hwnd)) {
            if (g_wasZoomed != zoomed && !g_fullscreen) {
                RECT rc;
                GetClientRect(hwnd, &rc);
                int areaH = std::max(
                    0L, rc.bottom - (BarShown() ? BarH() : 0));
                ActivateRestoreOverlay(rc.right, areaH);
            }
            g_wasZoomed = zoomed;
        }
        if (g_playlistWnd && IsWindowVisible(g_playlistWnd) && g_dockSide &&
            !g_fullscreen && !IsZoomed(hwnd) && !IsIconic(hwnd))
            DockPlaylistToMain();
        return 0;
    }
    case WM_APP_RESTORE_OVERLAY_HIDE:
        if ((int)wp == g_overlayGen) HideRestoreOverlay();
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
        // Throttled housekeeping (v2.0.19): enumerating video child
        // windows and re-checking ghost attributes every 500ms was
        // pure overhead once steady. 5s/1s is still responsive.
        static int tick = 0;
        tick++;
        if (tick % 2 == 0) SubclassVideoChildren();  // 1s: new mpv child drag-ready sooner (v2.0.27)
        if (tick % 2 == 0) EnsureChromeGhost();
        if (tick % 10 == 0) CheckAudioDeviceHotplug();  // 5s (v2.0.32)
        RefreshUi();
        // Actual cursor movement (not synthetic WM_MOUSEMOVE)
        // counts as activity and brings the bar back (v2.0.36).
        if (NoteMouseActivity() && g_fullscreen && !g_barVisible) {
            g_barVisible = true;
            SetCursorHidden(false);
            Layout();
        }
        if (g_fullscreen && g_set.barAutoHide && g_barVisible &&
            !g_menuOpen && !g_settingsOpen &&
            !g_mpv.GetFlag("pause", false) && NowMs() - g_lastMouseMs > 2500) {
            POINT pt; GetCursorPos(&pt);
            RECT rc; GetWindowRect(hwnd, &rc);
            if (pt.y < rc.bottom - BarH()) {
                g_barVisible = false;
                SetCursorHidden(true);
                Layout();
            }
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (NoteMouseActivity() && g_fullscreen && !g_barVisible) {
            g_barVisible = true;
            SetCursorHidden(false);
            Layout();
        }
        if (g_miniMode && !g_fullscreen) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            bool nearBottom = GET_Y_LPARAM(lp) >= rc.bottom - BarH();
            if (nearBottom != g_miniBarShown) {
                g_miniBarShown = nearBottom;
                Layout();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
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
    case WM_ERASEBKGND: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect((HDC)wp, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        if (BarShown()) {
            RECT bar = rc;
            bar.top = std::max(0L, rc.bottom - BarH());
            FillRect((HDC)wp, &bar, BarBrush());
            // Hairline where the bar meets the video + group divider.
            const ThemePalette& t = Theme();
            HBRUSH line = CreateSolidBrush(
                MixColor(t.barBg, t.barText, 0.20));
            RECT sep{rc.left, bar.top, rc.right, bar.top + 1};
            FillRect((HDC)wp, &sep, line);
            if (g_barDividerX[1] > 0) {
                int top = bar.top + DpiScale(40, g_dpi);
                RECT div{g_barDividerX[1], top, g_barDividerX[1] + 1,
                         top + DpiScale(24, g_dpi)};
                FillRect((HDC)wp, &div, line);
            }
            DeleteObject(line);
        }
        return 1;
    }
    case WM_CTLCOLORSTATIC: {
        // Status/time/music label and the trackbars sit on the bar.
        HDC dc = (HDC)wp;
        const ThemePalette& t = Theme();
        SetTextColor(dc, (HWND)lp == g_status
                             ? MixColor(t.barBg, t.barText, 0.72)
                             : t.barText);
        SetBkColor(dc, t.barBg);
        return (LRESULT)BarBrush();
    }
    case WM_DRAWITEM: {
        auto* dis = (DRAWITEMSTRUCT*)lp;
        if (dis->CtlType != ODT_BUTTON) return FALSE;
        const ThemePalette& t = Theme();
        // Toggle-on state uses the accent color (번역/CC/목록/음소거/업데이트).
        bool accent = false, mutedToggle = false;
        switch (dis->CtlID) {
        case ID_CAPTION_TOGGLE:
            accent = g_set.captionOn; mutedToggle = !g_set.captionOn; break;
        case ID_CC: accent = g_set.ccOn; break;
        case ID_PLAYLIST:
            accent = g_playlistWnd && IsWindowVisible(g_playlistWnd); break;
        case ID_MUTE: accent = g_set.muted; break;
        case ID_UPDATE: accent = true; break;
        default: break;
        }
        wchar_t text[64] = {};
        GetWindowTextW(dis->hwndItem, text, 64);
        BarIcon icon = ICON_NONE;
        switch (dis->CtlID) {
        case ID_OPEN: icon = ICON_OPEN; break;
        case ID_PLAY:
            icon = (text[0] == L'\u23F8' || text[0] == L'|')
                       ? ICON_PAUSE
                       : ICON_PLAY;
            break;
        case ID_BACK: icon = ICON_BACK; break;
        case ID_FWD: icon = ICON_FWD; break;
        case ID_SPEED: icon = ICON_SPEED; break;
        case ID_AUDIO: icon = ICON_AUDIO; break;
        case ID_CC: icon = ICON_CC; break;
        case ID_CAPTION_TOGGLE: icon = ICON_TRANSLATE; break;
        case ID_PLAYLIST: icon = ICON_PLAYLIST; break;
        case ID_MUTE: icon = g_set.muted ? ICON_MUTED : ICON_SPEAKER; break;
        case ID_UPDATE: icon = ICON_UPDATE; break;
        case ID_FULL: icon = ICON_FULL; break;
        case ID_SETTINGS: icon = ICON_SETTINGS; break;
        default: break;
        }
        // Icon-only buttons carry an accessibility label as window
        // text; only speed/CC/번역 draw icon + label.
        if (icon != ICON_NONE && icon != ICON_SPEED &&
            icon != ICON_CC && icon != ICON_TRANSLATE)
            text[0] = L'\0';
        HFONT font = (HFONT)SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0);
        DrawBarButton(dis->hDC, dis->rcItem, icon, text, accent,
                      mutedToggle,
                      (dis->itemState & ODS_SELECTED) != 0,
                      dis->hwndItem == g_hoverBtn,
                      (dis->itemState & ODS_DISABLED) != 0,
                      (dis->itemState & ODS_FOCUS) != 0, t, g_dpi, font);
        return TRUE;
    }
    case WM_APP_CAPTION_TOGGLE_DONE: {
        (void)lp;
        if (wp && g_captionRestartOnDone) {
            // Language/translate prefs applied; reload the audio page
            // shortly (SyncTick) so recognition restarts in the new
            // language. The caption toggle never schedules this.
            g_captionRestartDueMs = NowMs() + 700;
        }
        if (!wp) {
            // CDP apply failed: revert so the UI tells the truth.
            CaptionPrefs prev;
            {
                std::lock_guard<std::mutex> lk(g_captionApplyMu);
                prev = g_captionPrevPrefs;
            }
            if (CaptionPrefsFromSettings() != prev) {
                g_set.captionOn = prev.captionOn;
                g_set.translateOn = prev.translateOn;
                g_set.captionLang = prev.lang;
                g_set.translateLang = prev.target;
                SaveSettings();
            }
            g_statusNote = L"크롬 자막 설정을 바꾸지 못했습니다 (크롬 자막 설정에서 직접 바꿔주세요)";
            g_statusNoteMs = NowMs();
        }
        RefreshUi();
        return 0;
    }
    case WM_APP_CLIP_DONE: {
        auto* note = (std::wstring*)lp;
        if (note) {
            SetStatusNote(*note);
            delete note;
        }
        return 0;
    }
    case WM_APP_UPDATE:
        RefreshUi();
        RefreshSettingsUpdate();
        return 0;
    case WM_APP_REAPPLY_CHROME:
        // Caption settings tab closed. Captions on: back to ghost.
        // Captions off: Chrome was only opened for the settings page,
        // so close it again instead of leaving a ghost running.
        if (g_set.captionOn) ApplyChromeWindowMode();
        else CloseChromeIfCaptionOff();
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
    case WM_NOTIFY: {
        // Seek/volume sliders are custom-painted in SliderProc
        // (v2.0.25); this NM_CUSTOMDRAW path no longer fires because
        // the stock paint never runs. Kept as a harmless fallback.
        auto* nm = (NMHDR*)lp;
        if ((nm->idFrom == ID_SEEK || nm->idFrom == ID_VOL) &&
            nm->code == NM_CUSTOMDRAW) {
            auto* cd = (NMCUSTOMDRAW*)lp;
            const ThemePalette& t = Theme();
            if (cd->dwDrawStage == CDDS_PREPAINT) {
                FillRect(cd->hdc, &cd->rc, BarBrush());
                return CDRF_NOTIFYITEMDRAW;
            }
            if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                if (cd->dwItemSpec == TBCD_CHANNEL) {
                    FillRect(cd->hdc, &cd->rc, BarBrush());
                    RECT groove = cd->rc;
                    int mid = (groove.top + groove.bottom) / 2;
                    groove.top = mid - 2;
                    groove.bottom = mid + 2;
                    double frac = nm->idFrom == ID_SEEK
                        ? SendMessageW(g_seek, TBM_GETPOS, 0, 0) / 1000.0
                        : g_set.volume;
                    frac = std::clamp(frac, 0.0, 1.0);
                    int split = groove.left +
                        (int)((groove.right - groove.left) * frac);
                    RECT done = groove, rest = groove;
                    done.right = split;
                    rest.left = split;
                    HBRUSH ab = CreateSolidBrush(t.accent);
                    FillRect(cd->hdc, &done, ab);
                    DeleteObject(ab);
                    HBRUSH bb = CreateSolidBrush(t.btnBorder);
                    FillRect(cd->hdc, &rest, bb);
                    DeleteObject(bb);
                    return CDRF_SKIPDEFAULT;
                }
                if (cd->dwItemSpec == TBCD_THUMB) {
                    HBRUSH ab = CreateSolidBrush(t.accent);
                    FillRect(cd->hdc, &cd->rc, ab);
                    DeleteObject(ab);
                    HPEN pen = CreatePen(PS_SOLID, 1, t.btnBorder);
                    HPEN oldPen = (HPEN)SelectObject(cd->hdc, pen);
                    HBRUSH oldBrush = (HBRUSH)SelectObject(
                        cd->hdc, GetStockObject(NULL_BRUSH));
                    Rectangle(cd->hdc, cd->rc.left, cd->rc.top,
                              cd->rc.right, cd->rc.bottom);
                    SelectObject(cd->hdc, oldBrush);
                    SelectObject(cd->hdc, oldPen);
                    DeleteObject(pen);
                    return CDRF_SKIPDEFAULT;
                }
                return CDRF_SKIPDEFAULT;  // tics: none shown
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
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
        case ID_MUTE: ToggleMute(); break;
        case ID_UPDATE: OpenSettingsDialog(10); return 0;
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
        // Settings/progress windows are modeless (v2.0.18): when the
        // main window has focus its keys always work.
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (!ctrl && !alt && wp >= 'A' && wp <= 'Z') {
            // Remappable letter hotkeys (v2.0.23).
            if ((int)wp == g_set.keyMute) { ToggleMute(); return 0; }
            if ((int)wp == g_set.keyTop) { ToggleAlwaysOnTop(); return 0; }
            if ((int)wp == g_set.keyBookmark) { AddBookmark(); return 0; }
            if ((int)wp == g_set.keyFull) {
                SetFullscreen(!g_fullscreen);
                return 0;
            }
            if ((int)wp == g_set.keyOpen) { OpenDialog(); return 0; }
        }
        switch (wp) {
        case VK_SPACE: TogglePlay(); return 0;
        case VK_LEFT:
            if (shift) SubSeekLine(-1); else SeekRel(-g_set.skipSec);
            return 0;
        case VK_RIGHT:
            if (shift) SubSeekLine(1); else SeekRel(g_set.skipSec);
            return 0;
        case VK_PRIOR: GoChapterRel(-1); return 0;
        case VK_NEXT: GoChapterRel(1); return 0;
        case VK_F1: ShowHotkeys(); return 0;
        case VK_OEM_4: if (!ctrl && !alt) AdjustRate(-0.1); return 0;  // [
        case VK_OEM_6: if (!ctrl && !alt) AdjustRate(0.1); return 0;   // ]
        case VK_OEM_COMMA: if (!ctrl && !alt) FrameStep(-1); return 0;
        case VK_OEM_PERIOD: if (!ctrl && !alt) FrameStep(1); return 0;
        case '1': if (ctrl) SetAbPoint(false); return 0;
        case '2': if (ctrl) SetAbPoint(true); return 0;
        case '0': if (ctrl) ClearAbLoop(); return 0;
        case 'Z':
            if (!ctrl && !alt) {
                if (shift) AdjustAudioDelay(-100); else AdjustSubDelay(-100);
            }
            return 0;
        case 'X':
            if (!ctrl && !alt) {
                if (shift) AdjustAudioDelay(100); else AdjustSubDelay(100);
            }
            return 0;
        case VK_RETURN:
        case VK_F11: SetFullscreen(!g_fullscreen); return 0;
        case VK_ESCAPE:
            if (g_fullscreen) SetFullscreen(false);
            else if (g_miniMode) ToggleMiniMode();
            return 0;
        case 'U':
            if (ctrl && !alt) OpenUrlDialog();
            return 0;
        case 'O':  // Ctrl+O always opens (plain letter is remappable)
            if (ctrl && !alt) OpenDialog();
            return 0;
        }
        return 0;
    }
    case WM_RBUTTONDOWN:
        GetCursorPos(&g_rDownPt);
        g_rDown = true;
        return 0;
    case WM_RBUTTONUP: {
        POINT pt;
        GetCursorPos(&pt);
        if (!HandleRightDragGesture(pt)) ShowContextMenu(pt.x, pt.y);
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
    case WM_SYSCOMMAND:
        // v2.0.33: grab the restore overlay frame before the
        // restore is applied, so it can be shown in the same
        // WM_SIZE handling with the final video width.
        if ((wp & 0xFFF0) == SC_RESTORE && IsZoomed(hwnd) &&
            !IsIconic(hwnd) && !g_fullscreen) {
            int areaW = 0, areaH = 0;
            if (PredictRestoreArea(areaW, areaH) &&
                PrepareRestoreOverlay(areaW, areaH))
                ActivateRestoreOverlay(areaW, areaH);
        }
        if ((wp & 0xFFF0) == SC_MAXIMIZE && !IsZoomed(hwnd) &&
            !IsIconic(hwnd) && !g_fullscreen) {
            int areaW = 0, areaH = 0;
            if (PredictMaximizeArea(areaW, areaH) &&
                PrepareRestoreOverlay(areaW, areaH))
                ActivateRestoreOverlay(areaW, areaH);
        }
        if ((wp & 0xFFF0) == SC_MINIMIZE && g_set.trayMinimize &&
            !g_fullscreen) {
            if (AddTrayIcon()) {
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_APP_TRAY:
        if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
            RestoreFromTray();
        } else if (lp == WM_RBUTTONUP) {
            HMENU m = CreatePopupMenu();
            AppendMenuW(m, MF_STRING, 1, L"열기");
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(m, MF_STRING, 2, L"종료");
            POINT pt;
            GetCursorPos(&pt);
            SetForegroundWindow(hwnd);
            int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                     pt.x, pt.y, 0, hwnd, nullptr);
            DestroyMenu(m);
            if (cmd == 1) RestoreFromTray();
            else if (cmd == 2) {
                RemoveTrayIcon();
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
        }
        return 0;
    case WM_CLOSE: {
        // Background extraction/translation keeps running while the
        // player is used (v2.0.18); closing the player is the one
        // thing that must stop it, so confirm + cancel + wait for
        // the worker to actually finish before destroying.
        if (AnyJobRunning()) {
            if (!g_closeAfterJobs) {
                if (MessageBoxW(hwnd,
                                L"자막 추출/번역이 진행 중입니다.\n"
                                L"취소하고 종료할까요?",
                                L"EasyPlayer",
                                MB_YESNO | MB_ICONQUESTION) != IDYES)
                    return 0;
                g_closeAfterJobs = true;
                CancelAllJobs();
                SetStatusNote(L"작업 취소 중… 끝나면 종료합니다");
                if (g_progressWnd && IsWindow(g_progressWnd))
                    ShowWindow(g_progressWnd, SW_SHOWNOACTIVATE);
            }
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    }
    case WM_DESTROY: {
        DestroyRestoreOverlay();
        g_running = false;
        if (g_settingsWnd && IsWindow(g_settingsWnd))
            DestroyWindow(g_settingsWnd);
        if (g_progressWnd && IsWindow(g_progressWnd))
            DestroyWindow(g_progressWnd);
        RemoveTrayIcon();
        ClearRunningFlag(RunningFlagPath());
        SetCursorHidden(false);
        SaveCurrentPosition();
        SaveSettings();
        BroadcastCmd("{\"cmd\":\"pause\"}");
        // The dedicated Chrome must not outlive the player: close all
        // of its windows, verify the browser process is gone, and
        // force-kill the tree if it lingers (v2.0.38; posting WM_CLOSE
        // to one window left duplicates running).
        ShutdownDedicatedChrome("exit");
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
    // All settings writes during the test go to a temp file.
    g_settingsPathOverride = L"D:\\tmp\\easyplayer_selftest_settings.ini";
    DeleteFileW(g_settingsPathOverride.c_str());
    g_set = Settings();
    std::string log;
    auto check = [&](const char* name, bool ok, const std::string& detail = "") {
        log += std::string(ok ? "PASS " : "FAIL ") + name +
               (detail.empty() ? "" : " - " + detail) + "\n";
        return ok;
    };
    bool all = true;
    all &= check("version is 2.0.38", std::wstring(kAppVersion) == L"2.0.38",
                 WideToUtf8(kAppVersion));
    // settings roundtrip on a temp file (user settings untouched)
    {
        g_set.volume = 0.42; g_set.skipSec = 30; g_set.captionOn = false;
        g_set.ccOn = false; g_set.fileAssoc = 0;
        g_set.startMode = 1; g_set.recentOn = false; g_set.updateAuto = false;
        g_set.singleInstance = false; g_set.defaultRate = 1.5;
        g_set.trayMinimize = true; g_set.shuffle = true;
        g_set.resumePos = false; g_set.repeatMode = 2;
        g_set.aspectMode = 1; g_set.rotation = 90;
        g_set.brightness = 20; g_set.contrast = -10; g_set.saturation = 15;
        g_set.gamma = 7; g_set.flipH = true; g_set.deinterlace = true;
        g_set.toneMapping = 2; g_set.eqPreset = 3; g_set.channelMix = 1;
        g_set.audioDevice = "wasapi/{11111111-2222-3333-4444-555555555555}";
        g_set.audioDeviceLabel = L"테스트 스피커";
        g_set.loudnorm = false; g_set.audioDelayMs = 300;
        g_set.subAutoLoad = false; g_set.subFontSize = 70; g_set.subPos = 90;
        g_set.subBackOn = true; g_set.subBackColor = 3;
        g_set.subBackOpacity = 45;
        g_set.subColor = 1; g_set.subDelayMs = 250;
        g_set.subTranslateSource = "ja";
        g_set.subFileFormat = "srt";
        g_set.translateOn = false; g_set.captionLang = "ja-JP";
        g_set.translateLang = "en";
        g_set.theme = "blue"; g_set.iconSet = "fluent";
        g_set.barAutoHide = false; g_set.alwaysOnTop = true;
        g_set.lastFile = L"D:\\tmp\\last movie.mkv";
        g_set.lastPos = 123.5; g_set.lastDur = 600;
        g_set.recent = {L"D:\\tmp\\a.mkv", L"D:\\tmp\\b.mp3"};
        g_set.resume = {ResumeEntry{L"D:\\tmp\\a.mkv", 100, 600}};
        g_set.bookmarks = {ResumeEntry{L"D:\\tmp\\a.mkv", 42, 0}};
        SaveSettings();
        g_set = Settings();
        LoadSettings();
        all &= check("settings save/load roundtrip (all tabs)",
                     std::fabs(g_set.volume - 0.42) < 0.01 && g_set.skipSec == 30 &&
                     !g_set.captionOn &&
                     !g_set.ccOn && g_set.fileAssoc == 0 &&
                     g_set.startMode == 1 && !g_set.recentOn &&
                     !g_set.updateAuto && !g_set.singleInstance &&
                     g_set.trayMinimize && g_set.shuffle &&
                     std::fabs(g_set.defaultRate - 1.5) < 0.01 &&
                     !g_set.resumePos && g_set.repeatMode == 2 &&
                     g_set.aspectMode == 1 && g_set.rotation == 90 &&
                     g_set.brightness == 20 && g_set.contrast == -10 &&
                     g_set.saturation == 15 && g_set.gamma == 7 &&
                     g_set.flipH && !g_set.flipV && g_set.deinterlace &&
                     g_set.toneMapping == 2 && g_set.eqPreset == 3 &&
                     g_set.channelMix == 1 &&
                     g_set.audioDevice ==
                         "wasapi/{11111111-2222-3333-4444-555555555555}" &&
                     g_set.audioDeviceLabel == L"테스트 스피커" &&
                     !g_set.loudnorm &&
                     g_set.audioDelayMs == 300 && !g_set.subAutoLoad &&
                     g_set.subFontSize == 70 && g_set.subPos == 90 &&
                     g_set.subColor == 1 && g_set.subDelayMs == 250 &&
                     g_set.subBackOn && g_set.subBackColor == 3 &&
                     g_set.subBackOpacity == 45 &&
                     g_set.subTranslateSource == "ja" &&
                     g_set.subFileFormat == "srt" &&
                     Settings().subFileFormat == "smi" &&
                     !g_set.translateOn && g_set.captionLang == "ja-JP" &&
                     g_set.translateLang == "en" && g_set.theme == "blue" &&
                     g_themeIndex == ThemeIndexFromName("blue") &&
                     g_set.iconSet == "fluent" &&
                     g_iconSetIndex == IconSetIndexFromName("fluent") &&
                     !g_set.barAutoHide &&
                     g_set.alwaysOnTop &&
                     g_set.lastFile == L"D:\\tmp\\last movie.mkv" &&
                     std::fabs(g_set.lastPos - 123.5) < 0.01 &&
                     g_set.recent.size() == 2 &&
                     g_set.recent[1] == L"D:\\tmp\\b.mp3" &&
                     g_set.resume.size() == 1 &&
                     std::fabs(g_set.resume[0].pos - 100) < 0.01 &&
                     g_set.bookmarks.size() == 1 &&
                     std::fabs(g_set.bookmarks[0].pos - 42) < 0.01);
        {
            // Legacy soundOutput=0 (Chrome audible) must be ignored:
            // sound is always native, and the key is dropped on save.
            Settings keep = g_set;
            HANDLE lf = CreateFileW(g_settingsPathOverride.c_str(),
                                    GENERIC_WRITE, 0, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                    nullptr);
            const char* legacy = "captionOn=0\nsoundOutput=0\nvolume=0.5\n";
            DWORD lw = 0;
            if (lf != INVALID_HANDLE_VALUE) {
                WriteFile(lf, legacy, (DWORD)strlen(legacy), &lw, nullptr);
                CloseHandle(lf);
            }
            g_set = Settings();
            LoadSettings();
            bool legacyOk = lf != INVALID_HANDLE_VALUE &&
                            !g_set.captionOn && !MpvMuted() &&
                            ChromeAudioVolume() == 0.0;
            SaveSettings();
            std::string savedText;
            HANDLE rf = CreateFileW(g_settingsPathOverride.c_str(),
                                    GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                    nullptr);
            if (rf != INVALID_HANDLE_VALUE) {
                char rbuf[65536];
                DWORD rgot = 0;
                while (ReadFile(rf, rbuf, sizeof rbuf, &rgot, nullptr) &&
                       rgot > 0)
                    savedText.append(rbuf, rgot);
                CloseHandle(rf);
            }
            legacyOk = legacyOk &&
                       savedText.find("soundOutput") == std::string::npos;
            g_set = keep;
            SaveSettings();
            all &= check("legacy soundOutput ignored/dropped (v2.0.30)",
                         legacyOk);
        }
        {
            double minRatio = 99, minBorder = 99;
            bool purple = false;
            for (int i = 0; i < kThemeCount; i++) {
                const ThemePalette& t = kThemes[i];
                double ratios[] = {
                    ContrastRatio(t.barText, t.barBg),
                    ContrastRatio(t.btnText, t.btnBg),
                    ContrastRatio(t.accentText, t.accent),
                    ContrastRatio(t.toggleOffText, t.toggleOffBg),
                    ContrastRatio(t.listText, t.listBg),
                    ContrastRatio(t.listSelText, t.listSelBg)};
                for (double r : ratios) minRatio = std::min(minRatio, r);
                minBorder = std::min({minBorder,
                                      ContrastRatio(t.btnBorder, t.barBg),
                                      ContrastRatio(t.btnBorder, t.btnBg)});
                COLORREF cols[] = {t.barBg, t.btnBg, t.accent, t.listBg,
                                   t.listSelBg, t.toggleOffBg};
                for (COLORREF c : cols) {
                    int r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
                    // light purple / lavender: bright, blue+red over green
                    if (r > 170 && b > 190 && g < r - 15 && g < b - 15)
                        purple = true;
                }
            }
            char tb[160];
            snprintf(tb, sizeof tb, "themes=%d minText=%.2f minBorder=%.2f",
                     kThemeCount, minRatio, minBorder);
            all &= check("theme palette contrast/no light purple (stage 3)",
                         kThemeCount == 6 && minRatio >= 4.5 &&
                             minBorder >= 1.8 && !purple &&
                             ThemeIndexFromName("nope") == 0,
                         tb);
            ApplyTheme(0);
        }
        // v2.0.29 design system: render the main bar for all 6
        // skins + settings tab rows off-screen, pixel-check button
        // text/icon centering and dialog contrast, and leave BMP
        // captures in D:\tmp for eyeballing.
        {
            auto writeBmp = [](const std::wstring& path, void* bits,
                               int W, int H) {
                HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0,
                                       nullptr, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
                if (f == INVALID_HANDLE_VALUE) return false;
                BITMAPFILEHEADER fh{};
                fh.bfType = 0x4D42;
                fh.bfOffBits = sizeof(fh) + sizeof(BITMAPINFOHEADER);
                fh.bfSize = fh.bfOffBits + (DWORD)(W * H * 4);
                BITMAPINFOHEADER ih{};
                ih.biSize = sizeof(ih);
                ih.biWidth = W;
                ih.biHeight = -H;
                ih.biPlanes = 1;
                ih.biBitCount = 32;
                DWORD wr = 0;
                WriteFile(f, &fh, sizeof(fh), &wr, nullptr);
                WriteFile(f, &ih, sizeof(ih), &wr, nullptr);
                WriteFile(f, bits, (DWORD)(W * H * 4), &wr, nullptr);
                CloseHandle(f);
                return true;
            };
            bool designOk = ContrastRatio(kDlgText, kDlgBg) >= 10 &&
                            ContrastRatio(kDlgMuted, kDlgBg) >= 4.5 &&
                            ContrastRatio(kDlgAccent, kDlgBg) >= 4.5;
            int captures = 0;
            HFONT font = MakeUiFont(96, 14, FW_NORMAL);
            HFONT semi = MakeUiFont(96, 14, FW_SEMIBOLD);
            HFONT smallFont = MakeUiFont(96, 13, FW_NORMAL);
            // 6 skins (Lucide) + 4 icon sets (dark skin) captures
            for (int combo = 0; combo < kThemeCount + kIconSetCount;
                 combo++) {
                int ti = combo < kThemeCount ? combo : 0;
                g_iconSetIndex =
                    combo < kThemeCount ? 0 : combo - kThemeCount;
                const ThemePalette& t = kThemes[ti];
                const int W = 1100, H = 94;
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = W;
                bi.bmiHeader.biHeight = -H;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                HDC dc = CreateCompatibleDC(nullptr);
                HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS,
                                               &bits, nullptr, 0);
                HGDIOBJ old = SelectObject(dc, bmp);
                RECT full{0, 0, W, H};
                HBRUSH bg = CreateSolidBrush(t.barBg);
                FillRect(dc, &full, bg);
                DeleteObject(bg);
                // seek slider + time
                RECT seekRc{12, 2, W - 152, 30};
                RECT channel{22, 14, W - 162, 18};
                RECT thumb{400, 6, 411, 26};
                DrawSliderBar(dc, seekRc, channel, thumb, 0.42, t, 96,
                              true, false);
                SelectObject(dc, semi);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, t.barText);
                RECT timeRc{W - 144, 6, W - 12, 26};
                DrawTextW(dc, L"12:34 / 45:67", -1, &timeRc,
                          DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                // buttons: left group + right group (same metrics
                // as Layout at 96 DPI)
                struct Btn { BarIcon icon; const wchar_t* text; int w;
                             bool accent; bool muted; };
                Btn left[] = {{ICON_OPEN, L"", 38, false, false},
                              {ICON_PLAY, L"", 44, false, false},
                              {ICON_BACK, L"", 38, false, false},
                              {ICON_FWD, L"", 38, false, false}};
                Btn right[] = {{ICON_SPEED, L"1.0x", 68, false, false},
                               {ICON_AUDIO, L"", 38, false, false},
                               {ICON_CC, L"CC", 64, true, false},
                               {ICON_PLAYLIST, L"", 38, false, false},
                               {ICON_SPEAKER, L"", 34, false, false},
                               {ICON_TRANSLATE, L"번역", 64, true, false},
                               {ICON_FULL, L"", 38, false, false},
                               {ICON_SETTINGS, L"", 38, false, false}};
                int x = 12;
                for (auto& b : left) {
                    RECT r{x, 34, x + b.w, 70};
                    DrawBarButton(dc, r, b.icon, b.text, b.accent,
                                  b.muted, false, b.icon == ICON_PLAY,
                                  false, false, t, 96, semi);
                    x += b.w + 6;
                }
                int rightW = 68 + 6 + 38 + 6 + 64 + 6 + 38 + 6 + 34 +
                             6 + 88 + 6 + 64 + 6 + 38 + 6 + 38;
                int rx = W - 12 - rightW;
                for (size_t i = 0; i < sizeof(right) / sizeof(right[0]);
                     i++) {
                    auto& b = right[i];
                    RECT r{rx, 34, rx + b.w, 70};
                    DrawBarButton(dc, r, b.icon, b.text, b.accent,
                                  b.muted, false, false, false, false, t,
                                  96, semi);
                    rx += b.w + 6;
                    if (i == 4) {  // volume slider after mute
                        RECT volRc{rx, 38, rx + 88, 66};
                        RECT vch{rx + 10, 50, rx + 78, 54};
                        RECT vth{rx + 56, 42, rx + 67, 62};
                        DrawSliderBar(dc, volRc, vch, vth, 0.8, t, 96,
                                      false, false);
                        rx += 88 + 6;
                    }
                }
                SelectObject(dc, smallFont);
                SetTextColor(dc, MixColor(t.barBg, t.barText, 0.72));
                RECT stRc{14, 74, W - 14, 90};
                DrawTextW(dc, L"상태 표시줄 — 파일명.mkv", -1, &stRc,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                // pixel checks: accent pill present, bar bg corners
                auto px = [&](int pxX, int pxY) {
                    unsigned char* b =
                        (unsigned char*)bits + ((size_t)pxY * W + pxX) * 4;
                    return RGB(b[2], b[1], b[0]);
                };
                designOk = designOk && px(2, 92) == t.barBg &&
                           px(W - 3, 92) == t.barBg;
                std::wstring path =
                    combo < kThemeCount
                        ? L"D:\\tmp\\easyplayer_design_bar_" +
                              Utf8ToWide(t.id) + L".bmp"
                        : L"D:\\tmp\\easyplayer_design_bar_set_" +
                              Utf8ToWide(CurrentIconSet().id) + L".bmp";
                if (writeBmp(path, bits, W, H)) captures++;
                SelectObject(dc, old);
                DeleteObject(bmp);
                DeleteDC(dc);
            }
            g_iconSetIndex = IconSetIndexFromName(g_set.iconSet);
            // settings tab rows capture + selection pill pixel
            {
                const int W = 220, H = 36 * 6;
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = W;
                bi.bmiHeader.biHeight = -H;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                HDC dc = CreateCompatibleDC(nullptr);
                HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS,
                                               &bits, nullptr, 0);
                HGDIOBJ old = SelectObject(dc, bmp);
                for (int i = 0; i < 6; i++) {
                    RECT r{0, i * 36, W, i * 36 + 36};
                    DrawSettingsTabItem(dc, r, kSettingsTabs[i], i == 1,
                                        96, font, semi);
                }
                unsigned char* b =
                    (unsigned char*)bits + ((size_t)(36 + 18) * W + 60) * 4;
                designOk = designOk &&
                           RGB(b[2], b[1], b[0]) == kDlgSelBg;
                if (writeBmp(L"D:\\tmp\\easyplayer_design_settings_tabs.bmp",
                             bits, W, H))
                    captures++;
                SelectObject(dc, old);
                DeleteObject(bmp);
                DeleteDC(dc);
            }
            // icon+text ink is centered (번역, accent pill)
            {
                const int W = 92, H = 72;
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = W;
                bi.bmiHeader.biHeight = -H;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                HDC dc = CreateCompatibleDC(nullptr);
                HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS,
                                               &bits, nullptr, 0);
                HGDIOBJ old = SelectObject(dc, bmp);
                RECT r{14, 18, 78, 54};
                DrawBarButton(dc, r, ICON_TRANSLATE, L"번역", true, false,
                              false, false, false, false, kThemes[0], 96,
                              semi);
                int ink = 0, minX = W, maxX = -1, minY = H, maxY = -1;
                for (int yy = 0; yy < H; yy++)
                    for (int xx = 0; xx < W; xx++) {
                        unsigned char* b =
                            (unsigned char*)bits +
                            ((size_t)yy * W + xx) * 4;
                        if (RGB(b[2], b[1], b[0]) ==
                            kThemes[0].accentText) {
                            ink++;
                            minX = std::min(minX, xx);
                            maxX = std::max(maxX, xx);
                            minY = std::min(minY, yy);
                            maxY = std::max(maxY, yy);
                        }
                    }
                designOk = designOk && ink > 40 &&
                           std::abs((minX + maxX) / 2 - 46) <= 3 &&
                           std::abs((minY + maxY) / 2 - 36) <= 3;
                SelectObject(dc, old);
                DeleteObject(bmp);
                DeleteDC(dc);
            }
            DeleteObject(font);
            DeleteObject(semi);
            DeleteObject(smallFont);
            char db[128];
            snprintf(db, sizeof db, "captures=%d dlgContrast=%.1f",
                     captures, ContrastRatio(kDlgText, kDlgBg));
            all &= check("design system render/capture (v2.0.29)",
                         designOk && captures == kThemeCount + kIconSetCount + 1, db);
        }
        all &= check("caption pref parse",
                     ParseCaptionPref("{\"live_caption_enabled\":true}") == 1 &&
                     ParseCaptionPref("{\"live_caption_enabled\": false}") == 0 &&
                     ParseCaptionPref("{}") == -1);
        CaptionPrefs cp;
        std::string js = CaptionSetPrefJs(
            CaptionPrefs{true, false, "ja-JP", "en"});
        all &= check("caption prefs string/js (4 prefs)",
                     ParseCaptionPrefsString(
                         "caption=true;translate=false;lang=ja-JP;target=en",
                         cp) &&
                     cp.captionOn && !cp.translateOn && cp.lang == "ja-JP" &&
                     cp.target == "en" &&
                     js.find("live_caption_language") != std::string::npos &&
                     js.find("ja-JP") != std::string::npos &&
                     js.find("live_translate_target_language") !=
                         std::string::npos &&
                     SanitizeLangCode("ko';evil", "ko-KR") == "ko-KR");
        // repeat / recent / resume / audio detection logic
        g_set = Settings();
        AddRecentFile(L"D:\\tmp\\a.mkv");
        AddRecentFile(L"D:\\tmp\\b.mkv");
        AddRecentFile(L"D:\\tmp\\a.mkv");
        StoreResumePos(L"D:\\tmp\\a.mkv", 100, 600);
        double resumeMid = SavedResumePos(L"D:\\tmp\\a.mkv");
        StoreResumePos(L"D:\\tmp\\a.mkv", 595, 600);
        all &= check("repeat/recent/resume/audio logic",
                     NextIndexOnEof(0, 3, 0) == 1 &&
                     NextIndexOnEof(2, 3, 0) == -1 &&
                     NextIndexOnEof(2, 3, 1) == 2 &&
                     NextIndexOnEof(2, 3, 2) == 0 &&
                     g_set.recent.size() == 2 &&
                     g_set.recent[0] == L"D:\\tmp\\a.mkv" &&
                     std::fabs(resumeMid - 100) < 0.01 &&
                     SavedResumePos(L"D:\\tmp\\a.mkv") == 0 &&
                     IsAudioFile(L"x.MP3") && IsAudioFile(L"x.flac") &&
                     !IsAudioFile(L"x.mkv"));
        // restore production defaults for the rest of the test
        g_set = Settings();
        SaveSettings();
    }
    // File association with temporary extensions (v2.0.36 Windows
    // 11 method): register -> ProgID/OpenWithProgids/Capabilities
    // + UserChoice default with valid Hash -> unregister removes
    // all of it, restoring the original state. The real .mp4
    // UserChoice is never touched.
    {
        auto readUserChoice = []() {
            HKEY h = nullptr;
            std::wstring out;
            if (RegOpenKeyExW(HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer"
                    L"\\FileExts\\.mp4\\UserChoice",
                    0, KEY_READ, &h) == ERROR_SUCCESS) {
                wchar_t buf[256] = {};
                DWORD sz = sizeof buf;
                if (RegQueryValueExW(h, L"ProgId", nullptr, nullptr,
                                     (BYTE*)buf, &sz) == ERROR_SUCCESS)
                    out = buf;
                RegCloseKey(h);
            }
            return out;
        };
        auto keyExists = [](const wchar_t* key) {
            HKEY h = nullptr;
            bool ok = RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_READ,
                                    &h) == ERROR_SUCCESS;
            if (h) RegCloseKey(h);
            return ok;
        };
        std::wstring userChoiceBefore = readUserChoice();
        bool extKeyExisted = keyExists(L"Software\\Classes\\.eptestvideo");
        bool appKeyExisted =
            keyExists(L"Software\\Classes\\Applications\\EasyPlayer.exe");
        const wchar_t* exts[] = {L".eptestvideo", L".eptestmusic"};
        bool on[] = {true, true};
        bool off[] = {false, false};
        ApplyAssocCategory(exts, 2, on, L"EasyPlayer.Test",
                           L"EasyPlayer 테스트");
        std::wstring capVal;
        bool registered = IsAssocRegistered(L".eptestvideo",
                                            L"EasyPlayer.Test") &&
                          IsAssocRegistered(L".eptestmusic",
                                            L"EasyPlayer.Test") &&
                          keyExists(L"Software\\Classes\\EasyPlayer.Test"
                                    L"\\shell\\open\\command") &&
                          IsAssocDefault(L".eptestvideo",
                                         L"EasyPlayer.Test") &&
                          IsAssocDefault(L".eptestmusic",
                                         L"EasyPlayer.Test") &&
                          ReadRegString(
                              L"Software\\EasyPlayer\\Capabilities"
                              L"\\FileAssociations",
                              L".eptestvideo", capVal) &&
                          capVal == L"EasyPlayer.Test" &&
                          keyExists(L"Software\\RegisteredApplications");
        ApplyAssocCategory(exts, 2, off, L"EasyPlayer.Test",
                           L"EasyPlayer 테스트");
        std::wstring capValAfter;
        bool removed = !IsAssocRegistered(L".eptestvideo",
                                          L"EasyPlayer.Test") &&
                       !IsAssocDefault(L".eptestvideo",
                                       L"EasyPlayer.Test") &&
                       !ReadRegString(
                           L"Software\\EasyPlayer\\Capabilities"
                           L"\\FileAssociations",
                           L".eptestvideo", capValAfter) &&
                       !keyExists(L"Software\\Classes\\EasyPlayer.Test");
        if (!extKeyExisted) {
            RegDeleteTreeW(HKEY_CURRENT_USER,
                           L"Software\\Classes\\.eptestvideo");
            RegDeleteTreeW(HKEY_CURRENT_USER,
                           L"Software\\Classes\\.eptestmusic");
            RegDeleteTreeW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer"
                L"\\FileExts\\.eptestvideo");
            RegDeleteTreeW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer"
                L"\\FileExts\\.eptestmusic");
        }
        if (!appKeyExisted && CountAssocRegistered() == 0)
            RegDeleteTreeW(HKEY_CURRENT_USER,
                           L"Software\\Classes\\Applications\\EasyPlayer.exe");
        all &= check("file assoc Win11 default register/unregister (temp ext)",
                     registered && removed &&
                     readUserChoice() == userChoiceBefore,
                     "userChoice=" + WideToUtf8(userChoiceBefore));
    }

    // subtitle menu expansion units (v2.0.13): delay-baked save,
    // cue edit, explorer args, batch file collect + output naming.
    {
        std::wstring dir = L"D:\\tmp\\easyplayer_selftest_batch";
        std::wstring sub = dir + L"\\sub";
        SHCreateDirectoryExW(nullptr, sub.c_str(), nullptr);
        auto writeFile = [&](const std::wstring& path,
                             const std::string& body) {
            HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                   nullptr);
            DWORD w = 0;
            if (f != INVALID_HANDLE_VALUE) {
                WriteFile(f, body.data(), (DWORD)body.size(), &w, nullptr);
                CloseHandle(f);
            }
        };
        std::string enSrt =
            "1\n00:00:01,000 --> 00:00:03,000\nHello there\n\n"
            "2\n00:00:04,000 --> 00:00:05,500\nSecond line\n";
        writeFile(dir + L"\\a.en.srt", enSrt);
        writeFile(dir + L"\\b.srt", enSrt);
        writeFile(sub + L"\\c.smi", "<SAMI><BODY></BODY></SAMI>");
        writeFile(dir + L"\\d.txt", "not a subtitle");
        auto collected = CollectSubtitleFiles(dir);
        bool collectOk = collected.size() == 3 &&
                         IsSubtitleFile(L"x.SMI") && IsSubtitleFile(L"x.ass") &&
                         !IsSubtitleFile(L"x.mkv");
        std::wstring batchOut = TranslatedSubPath(dir + L"\\a.en.srt", "ko",
                                                  dir + L"\\a.en.srt",
                                                  "smi");
        // v2.0.28: <파일이름>.smi, no .ko, and an existing file does
        // not rename it to .translated (the user is asked instead).
        bool namingOk = batchOut == dir + L"\\a.en.smi";
        writeFile(batchOut, "taken");
        std::wstring resolved;
        namingOk = namingOk &&
                   TranslatedSubPath(dir + L"\\a.en.srt", "ko",
                                     dir + L"\\a.en.srt", "smi") ==
                       dir + L"\\a.en.smi" &&
                   // selftest: existing name -> would ask, never
                   // silently overwrite or rename
                   !ResolveSubtitleSavePath(nullptr, batchOut, resolved) &&
                   resolved == batchOut &&
                   ReadWholeFileUtf8(batchOut) == "taken" &&
                   ResolveSubtitleSavePath(
                       nullptr, dir + L"\\newname.smi", resolved) &&
                   resolved == dir + L"\\newname.smi";
        DeleteFileW(batchOut.c_str());
        std::vector<SubCue> cues = ParseSrt(enSrt);
        auto shifted = ShiftCues(cues, 500);
        bool shiftOk = shifted.size() == 2 &&
                       shifted[0].timing ==
                           "00:00:01,500 --> 00:00:03,500";
        auto clamped = ShiftCues(cues, -2000);
        shiftOk = shiftOk &&
                  clamped[0].timing == "00:00:00,000 --> 00:00:01,000";
        bool editOk = ApplyCueEdit(cues, 0, "Edited <b>line</b>") &&
                      cues[0].text == "Edited line" &&
                      !ApplyCueEdit(cues, 0, "   ") &&
                      cues[0].text == "Edited line" &&
                      !ApplyCueEdit(cues, 99, "nope");
        bool explorerOk =
            ExplorerSelectArgs(L"D:\\tmp\\a b\\movie.smi") ==
            L"/select,\"D:\\tmp\\a b\\movie.smi\"";
        // Delay-baked SMI save, read back through ffmpeg conversion.
        std::wstring smiOut = dir + L"\\edited.smi";
        bool saveOk = SaveEditedSubtitleFile(smiOut, cues, 500, "en");
        auto back = LoadSubtitleFileCues(smiOut);
        long long backStart = -1, backEnd = -1;
        if (!back.empty())
            ParseSrtTimingMs(back[0].timing, backStart, backEnd);
        saveOk = saveOk && back.size() == 2 &&
                 back[0].text.find("Edited line") != std::string::npos &&
                 backStart >= 1400 && backStart <= 1600;
        std::wstring srtOut = dir + L"\\edited.srt";
        saveOk = saveOk && SaveEditedSubtitleFile(srtOut, cues, -500, "en");
        auto backSrt = ParseSrt(ReadWholeFileUtf8(srtOut));
        saveOk = saveOk && backSrt.size() == 2 &&
                 backSrt[0].timing == "00:00:00,500 --> 00:00:02,500" &&
                 backSrt[0].text == "Edited line";
        char bb[256];
        snprintf(bb, sizeof bb,
                 "collect=%d naming=%d shift=%d edit=%d explorer=%d "
                 "save=%d back=%zu start=%lld",
                 collectOk, namingOk, shiftOk, editOk, explorerOk, saveOk,
                 back.size(), backStart);
        all &= check("subtitle menu expansion units (v2.0.13)",
                     collectOk && namingOk && shiftOk && editOk &&
                         explorerOk && saveOk,
                     bb);
        for (auto n : {L"a.en.srt", L"b.srt", L"d.txt", L"edited.smi",
                       L"edited.srt"})
            DeleteFileW((dir + L"\\" + n).c_str());
        DeleteFileW((sub + L"\\c.smi").c_str());
        RemoveDirectoryW(sub.c_str());
        RemoveDirectoryW(dir.c_str());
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
        touch(dir + L"\\movie.smi");
        found = FindSameNameSubtitle(dir + L"\\movie.mkv");
        all &= check("same-name subtitle (smi beats srt)",
                     found == dir + L"\\movie.smi", WideToUtf8(found));
        for (auto n : {L"movie.mkv", L"movie.en.srt", L"movie.ko.srt",
                       L"movie.srt", L"movie.smi", L"other.srt"})
            DeleteFileW((dir + L"\\" + n).c_str());
        RemoveDirectoryW(dir.c_str());
    }

    // subtitle translation units (stage 4): SRT parse/strip/write,
    // output naming, image codec + already-target detection, JSON
    // unescape, ffmpeg conversion of a .vtt file.
    {
        std::string srtText =
            "1\n00:00:01,000 --> 00:00:03,000\n"
            "<i>Hello</i> {\\pos(10,10)}world &amp; friends\n"
            "second line\n\n"
            "2\n00:00:04,000 --> 00:00:05,500\n12345\n\n"
            "3\n00:00:06,000 --> 00:00:08,000\n"
            "\xEC\x95\x88\xEB\x85\x95\xED\x95\x98\xEC\x84\xB8\xEC\x9A\x94\n";
        auto cues = ParseSrt(srtText);
        bool parseOk = cues.size() == 3 &&
                       cues[0].timing == "00:00:01,000 --> 00:00:03,000" &&
                       cues[0].text == "Hello world & friends second line" &&
                       CueNeedsTranslation(cues[0].text) &&
                       !CueNeedsTranslation(cues[1].text);
        std::wstring outPath = L"D:\\tmp\\easyplayer_selftest_tr.srt";
        bool writeOk = WriteSrtFile(
            outPath, cues, {"translated one", "12345", "translated three"});
        auto back = ParseSrt(ReadWholeFileUtf8(outPath));
        writeOk = writeOk && back.size() == 3 &&
                  back[0].text == "translated one" &&
                  back[2].timing == cues[2].timing;
        DeleteFileW(outPath.c_str());
        std::vector<SubCue> koCues = {
            {"00:00:01,000 --> 00:00:02,000",
             "\xEC\x9D\xB4\xEA\xB2\x83\xEC\x9D\x80 \xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4 "
             "\xEC\x9E\x90\xEB\xA7\x89\xEC\x9E\x85\xEB\x8B\x88\xEB\x8B\xA4. "
             "\xEB\x82\xB4\xEC\x9D\xBC \xEB\xA7\x8C\xEB\x82\x98\xEC\x9A\x94."}};
        g_set.subFileFormat = "smi";  // default format
        bool namingOk =
            // v2.0.28: 파일이름.smi, 한국어라고 .ko를 붙이지 않는다
            TranslatedSubPath(L"D:\\movies\\movie.mkv", "ko", L"") ==
                L"D:\\movies\\movie.smi" &&
            TranslatedSubPath(L"D:\\movies\\movie.mkv", "ko",
                              L"D:\\movies\\movie.smi") ==
                L"D:\\movies\\movie.smi" &&
            TranslatedSubPath(L"D:\\movies\\movie.mkv", "ko", L"",
                              "srt") == L"D:\\movies\\movie.srt" &&
            DefaultSubtitlePath(L"D:\\movies\\movie.mkv") ==
                L"D:\\movies\\movie.smi" &&
            TrackLangToSource("eng") == "en" &&
            TrackLangToSource("jpn") == "ja" &&
            TrackLangToSource("kor") == "ko";
        bool detectOk = IsImageSubCodec("hdmv_pgs_subtitle") &&
                        IsImageSubCodec("dvd_subtitle") &&
                        !IsImageSubCodec("subrip") &&
                        LooksAlreadyTarget(koCues, "ko") &&
                        !LooksAlreadyTarget(cues, "ko");
        bool jsonOk = JsonUnescape("\\uD83D\\uDE00") ==
                          "\xF0\x9F\x98\x80" &&
                      JsonUnescape(R"(a\nb\"c)") == "a\nb\"c";
        // ffmpeg: .vtt -> .srt conversion used for external files.
        std::wstring vtt = L"D:\\tmp\\easyplayer_selftest.vtt";
        std::wstring conv = L"D:\\tmp\\easyplayer_selftest_conv.srt";
        {
            HANDLE f = CreateFileW(vtt.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                   nullptr);
            const char* body =
                "WEBVTT\n\n00:00:01.000 --> 00:00:03.000\n"
                "Hello from vtt\n";
            DWORD w = 0;
            if (f != INVALID_HANDLE_VALUE) {
                WriteFile(f, body, (DWORD)strlen(body), &w, nullptr);
                CloseHandle(f);
            }
        }
        bool convOk = ConvertSubToSrt(vtt, -1, conv);
        auto convCues = convOk ? ParseSrt(ReadWholeFileUtf8(conv))
                               : std::vector<SubCue>();
        convOk = convOk && convCues.size() == 1 &&
                 convCues[0].text == "Hello from vtt";
        DeleteFileW(vtt.c_str());
        DeleteFileW(conv.c_str());
        // SMI (default format): write Korean cues, read back through
        // ffmpeg's SAMI demuxer, and check text + timing survive.
        std::wstring smi = L"D:\\tmp\\easyplayer_selftest_tr.smi";
        std::wstring smiConv = L"D:\\tmp\\easyplayer_selftest_smi_conv.srt";
        std::vector<std::string> koTexts = {
            "\xEC\x95\x88\xEB\x85\x95\xED\x95\x98\xEC\x84\xB8\xEC\x9A\x94 "
            "& <\xED\x85\x8C\xEC\x8A\xA4\xED\x8A\xB8>",
            "12345",
            "\xEB\xB2\x88\xEC\x97\xAD\xEB\x90\x9C \xEC\x84\xB8\xEB\xB2\x88\xEC\xA7\xB8 \xEC\xA4\x84"};
        bool smiOk = WriteSubtitleFile(smi, cues, koTexts, "ko");
        std::string smiRaw = ReadWholeFileUtf8(smi);
        smiOk = smiOk &&
                smiRaw.find("<SAMI>") != std::string::npos &&
                smiRaw.find("<SYNC Start=1000>") != std::string::npos &&
                smiRaw.find("&amp;") != std::string::npos &&
                ConvertSubToSrt(smi, -1, smiConv);
        auto smiCues = smiOk ? ParseSrt(ReadWholeFileUtf8(smiConv))
                             : std::vector<SubCue>();
        smiOk = smiOk && smiCues.size() >= 3 &&
                smiCues[0].text.find("\xEC\x95\x88\xEB\x85\x95") !=
                    std::string::npos &&
                smiCues[2].text.find("\xEB\xB2\x88\xEC\x97\xAD") !=
                    std::string::npos;
        DeleteFileW(smi.c_str());
        DeleteFileW(smiConv.c_str());
        char tb[256];
        snprintf(tb, sizeof tb, "parse=%d write=%d naming=%d detect=%d "
                               "json=%d conv=%d smi=%d cues=%zu smiCues=%zu",
                 parseOk, writeOk, namingOk, detectOk, jsonOk, convOk,
                 smiOk, cues.size(), smiCues.size());
        all &= check("subtitle translation units (stage 4 + smi)",
                     parseOk && writeOk && namingOk && detectOk && jsonOk &&
                         convOk && smiOk,
                     tb);
    }

    // whisper subtitle generation units (stage 5): model table, lang
    // mapping, log parsing, output naming, SHA-256, settings roundtrip,
    // bundled engine presence, ffmpeg 16kHz WAV extraction.
    {
        int pct = -1;
        std::string detected;
        double endSec = 0;
        bool parseOk =
            ParseWhisperProgress(
                "whisper_print_progress_callback: progress = 42%", pct) &&
            pct == 42 &&
            ParseWhisperDetectedLang(
                "whisper_full_with_state: auto-detected language: ko "
                "(p = 0.994945)",
                detected) &&
            detected == "ko" &&
            ParseWhisperSegmentEnd(
                "[00:01:23.000 --> 00:01:25.500] hello", endSec) &&
            std::fabs(endSec - 85.5) < 0.01;
        bool modelOk =
            kWhisperModelCount == 6 &&
            WhisperModelById("tiny").size == 77691713LL &&
            WhisperModelById("base").size == 147951465LL &&
            WhisperModelById("small").size == 487601967LL &&
            WhisperModelById("medium").size == 1533763059LL &&
            WhisperModelById("large-v3-turbo-q5_0").size ==
                574041195LL &&
            WhisperModelById("large-v3-turbo").size == 1624555275LL &&
            std::string(WhisperModelById("bogus").id) == "small" &&
            Settings().whisperModel == "small" &&
            WhisperLangCode("auto") == "auto" &&
            WhisperLangCode("ko") == "ko" &&
            WhisperLangCode("zh-CN") == "zh" &&
            WhisperLangCode("xx") == "auto" &&
            Settings().whisperLang == "auto" &&  // default: auto-recognize
            Settings().whisperDevice == "auto" &&  // default: GPU if present
            WhisperTranscribeCommand(L"m.bin", L"a.wav", "auto", L"out",
                                     8, true)
                    .find(L" -ng") == std::wstring::npos &&
            WhisperTranscribeCommand(L"m.bin", L"a.wav", "auto", L"out",
                                     8, false)
                    .find(L" -ng") != std::wstring::npos &&
            WhisperLangLabel("auto").find(L"자동인식") !=
                std::wstring::npos &&
            WhisperLangLabel("ja") == L"일본어";
        {
            std::string gpuName;
            modelOk = modelOk &&
                ParseWhisperGpuDevice(
                    "ggml_vulkan: 0 = NVIDIA GeForce RTX 3090 (NVIDIA) | uma: 0",
                    gpuName) &&
                gpuName == "NVIDIA GeForce RTX 3090 (NVIDIA)" &&
                !ParseWhisperGpuDevice("no GPU found", gpuName);
        }
        // Whole-file extraction command: no -ss/-t (playback position
        // must not matter), selected track mapped, 16kHz mono.
        {
            std::wstring cmd = WhisperExtractCommand(
                L"D:\\tmp\\movie file.mkv", 2, L"D:\\tmp\\out.wav");
            modelOk = modelOk &&
                      cmd.find(L" -ss ") == std::wstring::npos &&
                      cmd.find(L" -t ") == std::wstring::npos &&
                      cmd.find(L"-map 0:2") != std::wstring::npos &&
                      cmd.find(L"-ac 1 -ar 16000") != std::wstring::npos;
        }
        // Progress/settings dialogs: outer size must exceed the scaled
        // client size (caption+borders) at 100/150/200% DPI, and the
        // cancel button (client cw-116,ch-48,100x32) stays inside.
        {
            bool layoutOk = true;
            const int sizes[][2] = {{640, 540}, {500, 200}, {560, 220},
                                    {780, 580}, {784, 568}};
            for (int dpi : {96, 120, 144, 192}) {
                for (auto& sz : sizes) {
                    int ow = 0, oh = 0;
                    DialogOuterSize(sz[0], sz[1], dpi, ow, oh);
                    layoutOk = layoutOk &&
                               ow > DpiScale(sz[0], dpi) &&
                               oh > DpiScale(sz[1], dpi) &&
                               DpiScale(sz[0] - 16, dpi) <=
                                   DpiScale(sz[0], dpi) &&
                               DpiScale(sz[1] - 16, dpi) <=
                                   DpiScale(sz[1], dpi);
                }
            }
            modelOk = modelOk && layoutOk;
        }
        for (int i = 0; i < kWhisperModelCount; i++) {
            const auto& m = kWhisperModels[i];
            modelOk = modelOk && strlen(m.sha256) == 64 && m.size > 0 &&
                      std::wstring(m.url).find(m.fileName) !=
                          std::wstring::npos &&
                      std::wstring(m.url).find(
                          L"huggingface.co/ggerganov/whisper.cpp") !=
                          std::wstring::npos;
        }
        std::wstring dir = L"D:\\tmp\\easyplayer_selftest_whisper";
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        auto touch = [&](const std::wstring& path) {
            HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                   nullptr);
            if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        };
        g_set.subFileFormat = "smi";  // default format
        bool namingOk =
            WhisperOutputPath(dir + L"\\movie.mkv") ==
            dir + L"\\movie.smi";
        touch(dir + L"\\movie.smi");
        // Existing name stays movie.smi (ask overwrite, v2.0.28);
        // never movie.whisper.smi.
        namingOk = namingOk &&
                   WhisperOutputPath(dir + L"\\movie.mkv") ==
                       dir + L"\\movie.smi" &&
                   WhisperOutputPath(dir + L"\\movie.mkv", "srt") ==
                       dir + L"\\movie.srt";
        touch(dir + L"\\movie.srt");
        namingOk = namingOk &&
                   WhisperOutputPath(dir + L"\\movie.mkv", "srt") ==
                       dir + L"\\movie.srt";
        DeleteFileW((dir + L"\\movie.smi").c_str());
        DeleteFileW((dir + L"\\movie.srt").c_str());
        RemoveDirectoryW(dir.c_str());
        // SHA-256 known vector: "abc"
        std::wstring abcPath = L"D:\\tmp\\easyplayer_selftest_abc.bin";
        {
            HANDLE f = CreateFileW(abcPath.c_str(), GENERIC_WRITE, 0,
                                   nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            DWORD w = 0;
            if (f != INVALID_HANDLE_VALUE) {
                WriteFile(f, "abc", 3, &w, nullptr);
                CloseHandle(f);
            }
        }
        std::string sha;
        bool shaOk = Sha256FileHex(abcPath, sha) &&
                     sha == "ba7816bf8f01cfea414140de5dae2223b00361a396177"
                            "a9cb410ff61f20015ad";
        DeleteFileW(abcPath.c_str());
        // settings roundtrip for the whisper fields
        g_set.whisperModel = "large-v3-turbo";
        g_set.whisperLang = "ja";
        g_set.whisperDevice = "gpu";
        g_set.whisperAutoTranslate = true;
        g_set.subFileFormat = "srt";
        SaveSettings();
        g_set = Settings();
        LoadSettings();
        bool settingsOk = g_set.whisperModel == "large-v3-turbo" &&
                          g_set.whisperLang == "ja" &&
                          g_set.whisperDevice == "gpu" &&
                          g_set.whisperAutoTranslate &&
                          g_set.subFileFormat == "srt";
        g_set = Settings();
        SaveSettings();
        // bundled engine actually runs (packaging guard)
        std::atomic<bool> noCancel{false};
        std::string helpTail;
        int helpCode = RunCaptureProcess(
            QuoteArg(WhisperExePath()) + L" --help", noCancel, nullptr,
            &helpTail);
        bool engineOk = FileExists(WhisperExePath()) && helpCode == 0 &&
                        helpTail.find("whisper") != std::string::npos;
        // ffmpeg extraction shape used by the job (16kHz mono WAV)
        bool wavOk = true;
        std::string wavDetail = "no file";
        if (!file.empty()) {
            std::wstring wav = L"D:\\tmp\\easyplayer_selftest_16k.wav";
            std::wstring cmd = QuoteArg(FfmpegPath()) +
                               L" -hide_banner -nostdin -y -i " +
                               QuoteArg(file) +
                               L" -map 0:a:0 -vn -ac 1 -ar 16000 "
                               L"-c:a pcm_s16le " +
                               QuoteArg(wav);
            int code = RunCaptureProcess(cmd, noCancel, nullptr);
            unsigned char hdr[28] = {};
            DWORD got = 0;
            HANDLE f = CreateFileW(wav.c_str(), GENERIC_READ,
                                   FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                ReadFile(f, hdr, sizeof hdr, &got, nullptr);
                CloseHandle(f);
            }
            unsigned rate = got >= 28
                                ? (unsigned)hdr[24] | (hdr[25] << 8) |
                                      (hdr[26] << 16) | (hdr[27] << 24)
                                : 0;
            wavOk = code == 0 && got >= 28 && hdr[0] == 'R' &&
                    hdr[1] == 'I' && hdr[2] == 'F' && hdr[3] == 'F' &&
                    rate == 16000 && FileSizeOf(wav) > 44;
            wavDetail = "code=" + std::to_string(code) +
                        " rate=" + std::to_string(rate) +
                        " size=" + std::to_string(FileSizeOf(wav));
            DeleteFileW(wav.c_str());
        }
        char wb[320];
        snprintf(wb, sizeof wb,
                 "parse=%d model=%d naming=%d sha=%d settings=%d "
                 "engine=%d(help=%d) wav=%d %s",
                 parseOk, modelOk, namingOk, shaOk, settingsOk, engineOk,
                 helpCode, wavOk, wavDetail.c_str());
        all &= check("whisper generation units (stage 5)",
                     parseOk && modelOk && namingOk && shaOk && settingsOk &&
                         engineOk && wavOk,
                     wb);
    }
    // v2.0.25: seek slider visibility, skip icons, VAD + hallucination
    // filter + audio analysis.
    {
        bool sliderOk = true;
        double minRest = 99, minAccent = 99;
        for (int ti = 0; ti < kThemeCount; ti++) {
            const ThemePalette& t = kThemes[ti];
            minRest = std::min(minRest,
                               ContrastRatio(SliderRestColor(t), t.barBg));
            minAccent = std::min(minAccent,
                                 ContrastRatio(t.accent, t.barBg));
            for (int dpi : {96, 144, 192}) {
                int W = DpiScale(400, dpi), H = DpiScale(27, dpi);
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = W;
                bi.bmiHeader.biHeight = -H;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                HDC dc = CreateCompatibleDC(nullptr);
                HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS,
                                               &bits, nullptr, 0);
                HGDIOBJ old = SelectObject(dc, bmp);
                RECT rc{0, 0, W, H};
                int cx = DpiScale(162, dpi);
                RECT channel{DpiScale(10, dpi), H / 2 - 2,
                             DpiScale(390, dpi), H / 2 + 2};
                RECT thumb{cx - 5, H / 2 - 10, cx + 5, H / 2 + 10};
                DrawSliderBar(dc, rc, channel, thumb, 0.4, t, dpi, true,
                              false);
                auto px = [&](int x, int y) {
                    unsigned char* b = (unsigned char*)bits +
                                       ((size_t)y * W + x) * 4;
                    return RGB(b[2], b[1], b[0]);
                };
                int mid = H / 2;
                int thumbR = std::max(12, DpiScale(16, dpi)) / 2;
                // filled groove, rest groove, and thumb TOP (the part
                // the old strip repaint used to erase) all visible
                sliderOk = sliderOk &&
                           px(DpiScale(50, dpi), mid) == t.accent &&
                           px(DpiScale(350, dpi), mid) ==
                               SliderRestColor(t) &&
                           px(cx, mid - thumbR + DpiScale(3, dpi)) !=
                               t.barBg &&
                           px(cx, mid) == t.barText;  // thumb fill
                SelectObject(dc, old);
                DeleteObject(bmp);
                DeleteDC(dc);
            }
        }
        // Lucide rewind/fast-forward: ink in both halves, mirrored
        bool chevOk = true;
        for (bool right : {true, false}) {
            int W = 72, H = 64;
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = W;
            bi.bmiHeader.biHeight = -H;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            void* bits = nullptr;
            HDC dc = CreateCompatibleDC(nullptr);
            HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits,
                                           nullptr, 0);
            HGDIOBJ old = SelectObject(dc, bmp);
            RECT rc{0, 0, W, H};
            HBRUSH bg = CreateSolidBrush(RGB(0, 0, 0));
            FillRect(dc, &rc, bg);
            DeleteObject(bg);
            DrawBarIcon(dc, rc, right ? ICON_FWD : ICON_BACK,
                        RGB(255, 255, 255), 144);
            int leftInk = 0, rightInk = 0;
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    unsigned char* b = (unsigned char*)bits +
                                       ((size_t)y * W + x) * 4;
                    if (b[0] > 100) (x < W / 2 ? leftInk : rightInk)++;
                }
            chevOk = chevOk && leftInk > 20 && rightInk > 20;
            SelectObject(dc, old);
            DeleteObject(bmp);
            DeleteDC(dc);
        }
        char sb[160];
        snprintf(sb, sizeof sb, "minRest=%.2f minAccent=%.2f chev=%d",
                 minRest, minAccent, chevOk ? 1 : 0);
        all &= check("seek slider visible all skins/DPI + skip icons",
                     sliderOk && chevOk && minRest >= 2.5 &&
                         minAccent >= 3.0,
                     sb);
    }
    {
        int vadN = -1;
        bool vadOk =
            ParseWhisperVadSegments(
                "whisper_vad_segments_from_probs: Final speech segments "
                "after filtering: 280",
                vadN) &&
            vadN == 280 &&
            WhisperTranscribeCommand(L"m.bin", L"a.wav", "ja", L"out", 8,
                                     true, L"vad.bin")
                    .find(L"--vad -vm \"vad.bin\"") !=
                std::wstring::npos &&
            kVadModelSize == 885098 && strlen(kVadModelSha256) == 64;
        const char* phrase =
            "\xE3\x81\x94\xE8\xA6\x96\xE8\x81\xB4\xE3\x81\x82"
            "\xE3\x82\x8A\xE3\x81\x8C\xE3\x81\xA8\xE3\x81\x86"
            "\xE3\x81\x94\xE3\x81\x96\xE3\x81\x84\xE3\x81\xBE"
            "\xE3\x81\x97\xE3\x81\x9F";
        // repeated 30s phrase + one real cue -> phrases dropped
        std::vector<SubCue> cues = {
            {"00:00:00,000 --> 00:00:29,980", phrase},
            {"00:00:30,000 --> 00:00:59,980", phrase},
            {"00:01:00,000 --> 00:01:03,000", "hello there friend"}};
        auto st1 = FilterWhisperCues(cues, true);
        bool filterOk = cues.size() == 1 && st1.droppedPhrase == 2;
        // single short phrase with VAD + other cues -> kept (real outro)
        std::vector<SubCue> cues2 = {
            {"00:00:00,000 --> 00:00:03,000", "hello there friend"},
            {"00:00:04,000 --> 00:00:06,500", phrase}};
        FilterWhisperCues(cues2, true);
        filterOk = filterOk && cues2.size() == 2;
        // phrase as the only cue -> dropped
        std::vector<SubCue> cues3 = {
            {"00:00:00,000 --> 00:00:03,000", phrase}};
        FilterWhisperCues(cues3, true);
        filterOk = filterOk && cues3.empty();
        // sparse 30s window: dropped without VAD, capped with VAD
        std::vector<SubCue> cues4 = {
            {"00:00:00,000 --> 00:00:30,000", "short"}};
        auto st4 = FilterWhisperCues(cues4, false);
        filterOk = filterOk && cues4.empty() && st4.droppedSparse == 1;
        std::vector<SubCue> cues5 = {
            {"00:00:00,000 --> 00:29:59,000", "short line here"}};
        auto st5 = FilterWhisperCues(cues5, true);
        long long cs = 0, ce = 0;
        filterOk = filterOk && cues5.size() == 1 &&
                   st5.cappedDuration == 1 &&
                   ParseSrtTimingMs(cues5[0].timing, cs, ce) &&
                   ce - cs <= 15000;
        // audio analysis: silence vs tone WAVs written here
        auto writeWav = [](const std::wstring& path, bool tone) {
            HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0,
                                   nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE) return;
            int n = 16000 * 2;
            unsigned dataBytes = n * 2;
            unsigned char hdr[44] = {};
            memcpy(hdr, "RIFF", 4);
            unsigned riffSize = 36 + dataBytes;
            memcpy(hdr + 4, &riffSize, 4);
            memcpy(hdr + 8, "WAVEfmt ", 8);
            unsigned fmtSize = 16;
            memcpy(hdr + 16, &fmtSize, 4);
            hdr[20] = 1; hdr[22] = 1;
            unsigned rate = 16000, byteRate = 32000;
            memcpy(hdr + 24, &rate, 4);
            memcpy(hdr + 28, &byteRate, 4);
            hdr[32] = 2; hdr[34] = 16;
            memcpy(hdr + 36, "data", 4);
            memcpy(hdr + 40, &dataBytes, 4);
            DWORD w = 0;
            WriteFile(f, hdr, 44, &w, nullptr);
            for (int i = 0; i < n; i++) {
                short v = tone
                              ? (short)(12000 * std::sin(2 * 3.14159265 *
                                                         440 * i / 16000))
                              : 0;
                WriteFile(f, &v, 2, &w, nullptr);
            }
            CloseHandle(f);
        };
        std::wstring silWav = L"D:\\tmp\\easyplayer_selftest_sil.wav";
        std::wstring toneWav = L"D:\\tmp\\easyplayer_selftest_tone.wav";
        writeWav(silWav, false);
        writeWav(toneWav, true);
        WavAnalysis sil = AnalyzeWav16k(silWav);
        WavAnalysis ton = AnalyzeWav16k(toneWav);
        DeleteFileW(silWav.c_str());
        DeleteFileW(toneWav.c_str());
        bool analysisOk = sil.ok && sil.peakDb < -50 &&
                          sil.silenceRatio > 0.99 && ton.ok &&
                          ton.peakDb > -20 && ton.activeRatio > 0.9 &&
                          std::fabs(ton.durationSec - 2.0) < 0.01;
        char vb[200];
        snprintf(vb, sizeof vb,
                 "vad=%d filter=%d silPeak=%.0f tonePeak=%.0f "
                 "silRatio=%.2f active=%.2f",
                 vadOk ? 1 : 0, filterOk ? 1 : 0, sil.peakDb, ton.peakDb,
                 sil.silenceRatio, ton.activeRatio);
        all &= check("whisper VAD/hallucination filter/audio analysis",
                     vadOk && filterOk && analysisOk, vb);
    }

    // 폴더 열기: media files only, natural order, no recursion
    {
        std::wstring dir = L"D:\\tmp\\easyplayer_selftest_folder";
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        SHCreateDirectoryExW(nullptr, (dir + L"\\sub").c_str(), nullptr);
        auto touch = [&](const std::wstring& p) {
            HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        };
        touch(dir + L"\\ep10.mkv");
        touch(dir + L"\\ep2.mp4");
        touch(dir + L"\\song.mp3");
        touch(dir + L"\\note.txt");
        touch(dir + L"\\sub\\inner.mkv");
        auto media = CollectFolderMedia(dir);
        bool folderOk = media.size() == 3 &&
                        BaseName(media[0]) == L"ep2.mp4" &&
                        BaseName(media[1]) == L"ep10.mkv" &&
                        BaseName(media[2]) == L"song.mp3" &&
                        IsMediaFile(L"x.MKV") && IsMediaFile(L"x.flac") &&
                        !IsMediaFile(L"x.srt") && !IsMediaFile(L"x.txt");
        std::string detail;
        for (auto& m : media) detail += WideToUtf8(BaseName(m)) + " ";
        all &= check("folder open media collect (natural order)",
                     folderOk, detail);
        for (auto n : {L"ep10.mkv", L"ep2.mp4", L"song.mp3", L"note.txt"})
            DeleteFileW((dir + L"\\" + n).c_str());
        DeleteFileW((dir + L"\\sub\\inner.mkv").c_str());
        RemoveDirectoryW((dir + L"\\sub").c_str());
        RemoveDirectoryW(dir.c_str());
    }

    std::wstring err;
    all &= check("libmpv load", g_mpv.LoadDll(err), WideToUtf8(err));
    if (g_mpv.dll) {
        all &= check("mpv init (vo=null)", g_mpv.Init(nullptr, true, err), WideToUtf8(err));
    }
    if (g_mpv.h) {
        g_set.aspectMode = 1; g_set.rotation = 90;
        g_set.brightness = 20; g_set.contrast = -10; g_set.saturation = 15;
        g_set.subFontSize = 70; g_set.subPos = 90; g_set.subColor = 1;
        g_set.subBackOn = true; g_set.subBackColor = 0;
        g_set.subBackOpacity = 60;
        g_set.subDelayMs = 250; g_set.audioDelayMs = 300;
        ApplyMpvSettings();
        std::string aspect = g_mpv.GetString("video-aspect-override");
        std::string subColor = g_mpv.GetString("sub-color");
        char b[512];
        snprintf(b, sizeof b,
                 "aspect=%s rotate=%.0f bright=%.0f contrast=%.0f sat=%.0f "
                 "subSize=%.0f subPos=%.0f subColor=%s subDelay=%.3f "
                 "audioDelay=%.3f keepaspect=%d",
                 aspect.c_str(), g_mpv.GetDouble("video-rotate", -1),
                 g_mpv.GetDouble("brightness", 0),
                 g_mpv.GetDouble("contrast", 0),
                 g_mpv.GetDouble("saturation", 0),
                 g_mpv.GetDouble("sub-font-size", 0),
                 g_mpv.GetDouble("sub-pos", 0), subColor.c_str(),
                 g_mpv.GetDouble("sub-delay", 0),
                 g_mpv.GetDouble("audio-delay", 0),
                 g_mpv.GetFlag("keepaspect", false) ? 1 : 0);
        all &= check("mpv props applied (video/sub/audio delay)",
                     std::fabs(g_mpv.GetDouble("brightness", 0) - 20) < 0.5 &&
                     std::fabs(g_mpv.GetDouble("contrast", 0) + 10) < 0.5 &&
                     std::fabs(g_mpv.GetDouble("saturation", 0) - 15) < 0.5 &&
                     std::fabs(g_mpv.GetDouble("video-rotate", -1) - 90) < 0.5 &&
                     std::fabs(g_mpv.GetDouble("sub-font-size", 0) - 70) < 0.5 &&
                     std::fabs(g_mpv.GetDouble("sub-pos", 0) - 90) < 0.5 &&
                     std::fabs(g_mpv.GetDouble("sub-delay", 0) - 0.25) < 0.01 &&
                     std::fabs(g_mpv.GetDouble("audio-delay", 0) - 0.3) < 0.01 &&
                     g_mpv.GetFlag("keepaspect", false) &&
                     aspect.find("1.777") != std::string::npos, b);
        g_set.aspectMode = 3;  // 꽉 채우기
        ApplyMpvSettings();
        all &= check("mpv aspect fill (keepaspect off)",
                     !g_mpv.GetFlag("keepaspect", true));
        {
            // Subtitle background box (v2.0.36): on -> background-box
            // + #99 000000 (60% opacity black); off -> outline.
            std::string borderStyle = g_mpv.GetString("sub-border-style");
            std::string backColor = g_mpv.GetString("sub-back-color");
            bool backOnOk =
                borderStyle.find("background-box") != std::string::npos &&
                backColor.find("000000") != std::string::npos;
            g_set.subBackOn = false;
            ApplyMpvSettings();
            std::string borderOff = g_mpv.GetString("sub-border-style");
            all &= check("mpv subtitle background box on/off (v2.0.36)",
                         backOnOk &&
                             borderOff.find("outline") != std::string::npos,
                         "style=" + borderStyle + " back=" + backColor +
                             " off=" + borderOff);
        }
        g_set = Settings();
        ApplyMpvSettings();
    }
    bool serverOk = StartServer();
    all &= check("http server start", serverOk, "port=" + std::to_string(g_port));
    if (serverOk) {
        // Model download helper: real HTTP fetch from the local server
        // and a hard failure (closed port) that leaves no partial file.
        std::atomic<bool> noCancel{false};
        std::wstring dlPath = L"D:\\tmp\\easyplayer_selftest_dl.part";
        std::wstring dlErr;
        long long dlProgress = 0;
        wchar_t dlUrl[256];
        swprintf(dlUrl, 256,
                 L"http://127.0.0.1:%d/fake-versions.json?v=9.9.9", g_port);
        bool dlOk = DownloadFileWinHttp(
            dlUrl, dlPath, 0,
            [&](long long downloaded, long long) {
                dlProgress = downloaded;
            },
            noCancel, dlErr);
        std::string dlBody = ReadWholeFileUtf8(dlPath);
        dlOk = dlOk && dlProgress > 0 &&
               dlBody.find("easyplayer") != std::string::npos;
        DeleteFileW(dlPath.c_str());
        std::wstring failErr;
        bool failOk = !DownloadFileWinHttp(L"http://127.0.0.1:1/model.bin",
                                           dlPath, 100, nullptr, noCancel,
                                           failErr) &&
                      !failErr.empty() && !FileExists(dlPath);
        all &= check("whisper model download helper (local + failure)",
                     dlOk && failOk, WideToUtf8(failErr));
    }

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
        // ---- stage 2: context menu structure + check states ----
        {
            // SMI (default format) reload: write a Korean .smi, add it
            // to mpv, and confirm the cue text is actually displayed
            // (sub-text) at the current position.
            {
                std::wstring smi = L"D:\\tmp\\easyplayer_selftest.smi";
                std::vector<SubCue> smiCues = {
                    {"00:00:00,000 --> 01:00:00,000", "x"}};
                std::string koText =
                    "\xEC\x95\x88\xEB\x85\x95\xED\x95\x98\xEC\x84\xB8"
                    "\xEC\x9A\x94 \xEC\x9D\xB4\xEA\xB2\x83\xEC\x9D\x80 "
                    "SMI \xEC\x9E\x90\xEB\xA7\x89\xEC\x9E\x85\xEB\x8B"
                    "\x88\xEB\x8B\xA4";
                bool smiWrite = WriteSmiFile(smi, smiCues, {koText}, "ko");
                g_set.ccOn = true;
                g_mpv.Cmd({"sub-add", WideToUtf8(smi), "select"});
                std::string subText;
                for (int i = 0; i < 20; i++) {
                    Sleep(200);
                    subText = g_mpv.GetString("sub-text");
                    if (subText.find("SMI") != std::string::npos) break;
                }
                all &= check("smi subtitle loads + displays in mpv",
                             smiWrite &&
                                 subText.find(koText) != std::string::npos,
                             subText);
                DeleteFileW(smi.c_str());
            }
            // External subtitle so the 자막 트랙 submenu has a real track.
            std::wstring srt = L"D:\\tmp\\easyplayer_selftest.srt";
            {
                HANDLE f = CreateFileW(srt.c_str(), GENERIC_WRITE, 0,
                                       nullptr, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
                const char* body =
                    "1\n00:00:00,000 --> 00:00:10,000\nselftest subtitle\n";
                DWORD w = 0;
                if (f != INVALID_HANDLE_VALUE) {
                    WriteFile(f, body, (DWORD)strlen(body), &w, nullptr);
                    CloseHandle(f);
                }
            }
            g_set.ccOn = true;
            g_mpv.Cmd({"sub-add", WideToUtf8(srt), "select"});
            g_externalSubAdded = true;
            Sleep(300);
            RefreshTracks();
            int subIdx = -1, subId = -1, audioId = -1;
            bool hasVideo = false;
            int si = 0;
            for (auto& t : g_tracks) {
                if (t.type == "video") hasVideo = true;
                if (t.type == "audio" && audioId < 0) audioId = t.id;
                if (t.type == "sub") {
                    // The SMI reload check above added a track first;
                    // the selected one (this .srt) is what the menu
                    // must show checked.
                    if (t.selected) { subIdx = si; subId = t.id; }
                    si++;
                }
            }
            // Preset every checked state the menu must reflect.
            g_set.repeatMode = 2; g_set.aspectMode = 1; g_set.rotation = 90;
            g_set.muted = true; g_set.ccOn = true;
            g_set.captionOn = true; g_set.subDelayMs = 500;
            g_set.recentOn = true; g_set.recent = {file};
            g_set.skipSec = 10;
            g_set.theme = "green";
            g_set.whisperModel = "small";
            ApplyTheme(ThemeIndexFromName("green"));
            SaveSettings();
            ApplyMpvSettings();
            ApplyVolume();
            struct MItem { int id; std::wstring text; UINT state; int depth; };
            std::vector<MItem> items;
            std::function<void(HMENU, int)> walk = [&](HMENU m, int depth) {
                int n = GetMenuItemCount(m);
                for (int i = 0; i < n; i++) {
                    wchar_t buf[256] = {};
                    GetMenuStringW(m, i, buf, 256, MF_BYPOSITION);
                    items.push_back({(int)GetMenuItemID(m, i), buf,
                                     GetMenuState(m, i, MF_BYPOSITION),
                                     depth});
                    HMENU sub = GetSubMenu(m, i);
                    if (sub) walk(sub, depth + 1);
                }
            };
            HMENU menu = BuildContextMenu();
            walk(menu, 0);
            DestroyMenu(menu);
            auto findId = [&](int id) -> const MItem* {
                for (auto& it : items) if (it.id == id) return &it;
                return nullptr;
            };
            auto findText = [&](const wchar_t* part) -> const MItem* {
                for (auto& it : items)
                    if (it.text.find(part) != std::wstring::npos) return &it;
                return nullptr;
            };
            std::wstring top;
            for (auto& it : items)
                if (it.depth == 0 && !it.text.empty()) top += it.text + L"|";
            const MItem* open = findId(ID_MENU_OPEN);
            const MItem* mute = findId(ID_MENU_MUTE);
            const MItem* play = findId(ID_MENU_PLAY);
            const MItem* back = findId(ID_MENU_BACK);
            const MItem* shot = findId(ID_MENU_SHOT_SUB);
            const MItem* recent = findId(ID_RECENT_BASE);
            const MItem* delay = findText(L"자막 지연");
            const MItem* subTr = findId(ID_MENU_SUB_TRANSLATE);
            const MItem* whisperItem = findText(L"영상 자막 추출");
            const MItem* explorerItem = findId(ID_MENU_SUB_EXPLORER);
            const MItem* batchFiles = findId(ID_MENU_BATCH_FILES);
            const MItem* batchFolder = findId(ID_MENU_BATCH_FOLDER);
            const MItem* saveSmi = findId(ID_MENU_SUB_SAVE_SMI);
            const MItem* saveSrt = findId(ID_MENU_SUB_SAVE_SRT);
            const MItem* saveAs = findId(ID_MENU_SUB_SAVE_AS);
            const MItem* editItem = findId(ID_MENU_SUB_EDIT);
            int speedChecked = 0, speedItems = 0;
            for (int i = 0; i < kRateCount; i++) {
                const MItem* it = findId(ID_SPEED_BASE + i);
                if (it) {
                    speedItems++;
                    if (it->state & MF_CHECKED) speedChecked++;
                }
            }
            auto checked = [&](int id) {
                const MItem* it = findId(id);
                return it && (it->state & MF_CHECKED);
            };
            int whisperEntries = 0;
            for (auto& it : items)
                if (it.text.find(L"영상 자막 추출") != std::wstring::npos)
                    whisperEntries++;
            bool structureOk =
                top == L"열기|재생|영상|소리|자막|재생목록|스킨|파일 정보|설정…\tF1|정보|종료|" &&
                checked(ID_THEME_BASE + ThemeIndexFromName("green")) &&
                findId(ID_THEME_BASE) && findId(ID_THEME_BASE + 5) &&
                open && open->text.find(L"Ctrl+O") != std::wstring::npos &&
                findId(ID_MENU_OPEN_FOLDER) && findId(ID_MENU_STOP) &&
                findId(ID_MENU_INFO) && findId(ID_MENU_EXIT) &&
                findId(ID_MENU_PLAYLIST) && findText(L"목록 창 열기/닫기") &&
                mute && mute->text.find(L"\tM") != std::wstring::npos &&
                checked(ID_MENU_MUTE) &&
                play && play->text.find(L"Space") != std::wstring::npos &&
                back && back->text.find(L"-10초") != std::wstring::npos &&
                speedItems == 6 && speedChecked == 1 &&
                checked(ID_SPEED_BASE + 2) &&  // 1.0x
                checked(ID_REPEAT_BASE + 2) && checked(ID_ASPECT_BASE + 1) &&
                checked(ID_ROTATE_BASE + 1) &&
                !findText(L"소리 출력") && !findText(L"크롬에서 소리") &&
                findText(L"오디오 출력장치") &&
                findId(ID_AUDIO_DEVICE_BASE) &&
                checked(ID_AUDIO_DEVICE_BASE) &&
                checked(ID_MENU_CC_TOGGLE) &&
                checked(ID_MENU_CAPTION_TOGGLE) &&
                !checked(ID_MENU_SUB_OFF) &&
                checked(ID_AUDIO_BASE) &&
                (subIdx < 0 || checked(ID_SUB_BASE + subIdx)) &&
                recent && recent->text.find(BaseName(file)) == 0 &&
                delay && delay->text.find(L"+0.50초") != std::wstring::npos &&
                subTr && subTr->text.find(L"번역") != std::wstring::npos &&
                !(subTr->state & MF_GRAYED) &&
                whisperItem &&
                whisperItem->text == L"영상 자막 추출…" &&
                whisperItem->id == ID_MENU_WHISPER &&
                !(whisperItem->state & MF_GRAYED) &&
                whisperEntries == 1 &&  // single entry (v2.0.26)
                !findText(L"현재 재생 파일에서 추출") &&
                !findText(L"파일 선택해서 추출") &&
                !findText(L"모델로 현재 파일 추출") &&
                !findText(L"추출 음성 언어") &&
                explorerItem &&
                explorerItem->text.find(L"탐색기") != std::wstring::npos &&
                !(explorerItem->state & MF_GRAYED) &&
                findText(L"자막 파일 열기 (탐색기)") &&
                findText(L"일괄 번역") &&
                batchFiles && !(batchFiles->state & MF_GRAYED) &&
                batchFolder && !(batchFolder->state & MF_GRAYED) &&
                findText(L"수정된 자막 저장") &&
                saveSmi && saveSmi->text.find(L"SMI") != std::wstring::npos &&
                saveSrt && saveSrt->text.find(L"SRT") != std::wstring::npos &&
                saveAs && editItem && editItem->depth == 1 &&
                editItem->text == L"자막 편집기…" &&
                !findId(ID_MENU_HOTKEYS) && !findId(ID_MENU_HOTKEY_EDIT) &&
                !findText(L"단축키 바꾸기") &&
                shot && (!hasVideo || !(shot->state & MF_GRAYED)) &&
                findId(ID_MENU_AB_A) && findId(ID_MENU_FRAME_FWD) &&
                findId(ID_MENU_SPEED_UP) && findId(ID_MENU_BOOKMARK_ADD) &&
                findId(ID_MENU_SUB_NEXT) && findId(ID_MENU_SETTINGS) &&
                findId(ID_MENU_FILE_INFO) && findText(L"챕터") &&
                findText(L"구간 반복") && findText(L"북마크") &&
                findId(ID_MENU_FLIP_H) && findId(ID_MENU_DEINTERLACE) &&
                findId(ID_EQ_BASE) && findId(ID_CHANNEL_BASE) &&
                findId(ID_TONE_BASE) && findId(ID_COLOR_PRESET_BASE) &&
                findId(ID_SUBSTYLE_BASE) && findId(ID_MENU_SECONDARY_OFF) &&
                findText(L"이중 자막") && findText(L"이퀄라이저") &&
                findId(ID_MENU_OPEN_FOLDER_REC) &&
                findId(ID_MENU_PLAYLIST_SAVE) && findId(ID_MENU_SHUFFLE) &&
                findId(ID_MENU_ALWAYS_TOP) && findId(ID_MENU_WINSIZE_FIT) &&
                findText(L"하위 폴더 포함") && findText(L"섞기");
            char mb[512];
            snprintf(mb, sizeof mb, "top=%s items=%zu subIdx=%d hasVideo=%d",
                     WideToUtf8(top).c_str(), items.size(), subIdx,
                     hasVideo ? 1 : 0);
            all &= check("context menu structure/checks (stage 2)",
                         structureOk, mb);
            // Recent off: submenu shows the disabled state, not stale files.
            g_set.recentOn = false;
            items.clear();
            menu = BuildContextMenu();
            walk(menu, 0);
            DestroyMenu(menu);
            const MItem* recentOff = findText(L"최근 파일 기록 꺼짐");
            all &= check("recent menu disabled when recording off",
                         recentOff && (recentOff->state & MF_GRAYED) &&
                         !findId(ID_RECENT_BASE));
            g_set.recentOn = true;
            // No file playing: the single 영상 자막 추출… item stays
            // enabled (the window opens in file-pick state) and no
            // split current-file/pick-file/model items remain, in
            // both the right-click 자막 menu and the CC menu.
            {
                bool savedHasFile;
                {
                    std::lock_guard<std::mutex> lk(g_st.mu);
                    savedHasFile = g_st.hasFile;
                    g_st.hasFile = false;
                }
                auto singleWhisperEntry = [&]() {
                    int count = 0;
                    const MItem* only = nullptr;
                    for (auto& it : items)
                        if (it.text.find(L"영상 자막 추출") !=
                            std::wstring::npos) {
                            count++;
                            only = &it;
                        }
                    return count == 1 && only &&
                           only->id == ID_MENU_WHISPER &&
                           only->text == L"영상 자막 추출…" &&
                           !(only->state & MF_GRAYED) &&
                           !findText(L"현재 재생 파일에서 추출") &&
                           !findText(L"파일 선택해서 추출");
                };
                items.clear();
                menu = BuildContextMenu();
                walk(menu, 0);
                DestroyMenu(menu);
                bool noFileOk = singleWhisperEntry();
                items.clear();
                menu = BuildSubMenu();
                walk(menu, 0);
                DestroyMenu(menu);
                noFileOk = noFileOk && singleWhisperEntry();
                // 자막 편집기 inside the CC (자막) menu (v2.0.28), once
                {
                    int editCount = 0;
                    const MItem* edit = nullptr;
                    for (auto& it : items)
                        if (it.id == ID_MENU_SUB_EDIT) {
                            editCount++;
                            edit = &it;
                        }
                    noFileOk = noFileOk && editCount == 1 && edit &&
                               edit->depth == 0 &&
                               edit->text == L"자막 편집기…";
                }
                {
                    std::lock_guard<std::mutex> lk(g_st.mu);
                    g_st.hasFile = savedHasFile;
                }
                all &= check("single whisper entry, no file (ctx+CC)",
                             noFileOk);
            }

            // ---- menu commands actually change state + settings ----
            HandleMenuCommand(ID_SPEED_BASE + 4);  // 1.5x
            bool speedOk = std::fabs(g_rate - 1.5) < 0.01 &&
                           std::fabs(g_set.defaultRate - 1.5) < 0.01 &&
                           std::fabs(g_mpv.GetDouble("speed", 1) - 1.5) < 0.01;
            HandleMenuCommand(ID_SPEED_BASE + 2);  // back to 1.0x
            HandleMenuCommand(ID_REPEAT_BASE + 1);
            HandleMenuCommand(ID_ASPECT_BASE + 2);  // 4:3
            std::string aspect43 = g_mpv.GetString("video-aspect-override");
            HandleMenuCommand(ID_ROTATE_BASE + 2);  // 180
            bool videoOk = g_set.repeatMode == 1 && g_set.aspectMode == 2 &&
                           aspect43.find("1.333") != std::string::npos &&
                           g_set.rotation == 180 &&
                           std::fabs(g_mpv.GetDouble("video-rotate", -1) - 180) < 0.5;
            HandleMenuCommand(ID_ASPECT_BASE + 0);
            HandleMenuCommand(ID_ROTATE_BASE + 0);
            // Sound always native (v2.0.30): mpv never routing-muted,
            // Chrome never muted and only at caption-minimum volume.
            ApplyVolume();
            bool soundOk = !MpvMuted() && !ChromeMuted() &&
                           !g_mpv.GetFlag("mute", true) &&
                           std::fabs(ChromeAudioVolume() -
                                     kChromeCaptionVolume) < 1e-9;
            HandleMenuCommand(ID_MENU_MUTE);  // was muted -> unmute
            soundOk = soundOk && !g_set.muted &&
                      !g_mpv.GetFlag("mute", true);
            HandleMenuCommand(ID_SUBDELAY_BASE + 5);  // +500: 500 -> 1000
            bool delayOk = g_set.subDelayMs == 1000 &&
                           std::fabs(g_mpv.GetDouble("sub-delay", 0) - 1.0) < 0.01;
            HandleMenuCommand(ID_SUBDELAY_BASE + 1);  // -500 -> 500
            HandleMenuCommand(ID_SUBDELAY_BASE + 3);  // 초기화
            delayOk = delayOk && g_set.subDelayMs == 0 &&
                      std::fabs(g_mpv.GetDouble("sub-delay", 9)) < 0.01 &&
                      g_statusNote.find(L"자막 지연") != std::wstring::npos;
            // Audio track select (Chrome follows via SendLoadCmd).
            HandleMenuCommand(ID_AUDIO_BASE + 0);
            bool audioOk = audioId < 0 ||
                           g_mpv.GetString("aid") == std::to_string(audioId);
            // Subtitle off / track select / CC toggle.
            HandleMenuCommand(ID_MENU_SUB_OFF);
            bool subOk = !g_set.ccOn && g_mpv.GetString("sid") == "no";
            if (subIdx >= 0) {
                HandleMenuCommand(ID_SUB_BASE + subIdx);
                subOk = subOk && g_set.ccOn &&
                        g_mpv.GetString("sid") == std::to_string(subId);
            }
            HandleMenuCommand(ID_MENU_CC_TOGGLE);
            subOk = subOk && !g_set.ccOn;
            HandleMenuCommand(ID_MENU_CC_TOGGLE);
            subOk = subOk && g_set.ccOn;
            // Screenshot PNG to D:\tmp (vo=null falls back to video frame).
            std::wstring shotPath;
            bool shotOk = CaptureScreenshotTo(L"D:\\tmp", shotPath);
            if (shotOk) {
                HANDLE f = CreateFileW(shotPath.c_str(), GENERIC_READ,
                                       FILE_SHARE_READ, nullptr,
                                       OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
                unsigned char hdr[4] = {};
                DWORD got = 0;
                if (f != INVALID_HANDLE_VALUE) {
                    ReadFile(f, hdr, 4, &got, nullptr);
                    CloseHandle(f);
                }
                shotOk = got == 4 && hdr[0] == 0x89 && hdr[1] == 'P' &&
                         hdr[2] == 'N' && hdr[3] == 'G';
                DeleteFileW(shotPath.c_str());
            }
            // Stop -> paused at 0; play toggle resumes/pauses.
            SeekTo(2.0);
            if (g_mpv.GetFlag("pause", false)) TogglePlay();
            Sleep(600);
            double beforeStop = g_mpv.GetDouble("time-pos", 0);
            HandleMenuCommand(ID_MENU_STOP);
            Sleep(500);
            double afterStop = g_mpv.GetDouble("time-pos", 99);
            // First frame timestamp can be 0.5s in some files (mpg).
            bool stopOk = beforeStop > 0.5 && g_mpv.GetFlag("pause", false) &&
                          afterStop < 1.0 && afterStop < beforeStop - 2.0 &&
                          g_statusNote == L"정지";
            HandleMenuCommand(ID_MENU_PLAY);
            bool playOk = !g_mpv.GetFlag("pause", true);
            HandleMenuCommand(ID_MENU_PLAY);
            playOk = playOk && g_mpv.GetFlag("pause", false);
            // Menu changes persisted to the settings file.
            LoadSettings();
            bool persistOk = g_set.repeatMode == 1 && g_set.aspectMode == 0 &&
                             g_set.rotation == 0 &&
                             g_set.subDelayMs == 0 && !g_set.muted &&
                             std::fabs(g_set.defaultRate - 1.0) < 0.01;
            // Skin menu command: applies at once and saves the name.
            HandleMenuCommand(ID_THEME_BASE + ThemeIndexFromName("orange"));
            bool themeOk = g_set.theme == "orange" &&
                           g_themeIndex == ThemeIndexFromName("orange");
            LoadSettings();
            themeOk = themeOk && g_set.theme == "orange" &&
                      g_themeIndex == ThemeIndexFromName("orange");
            char cb[512];
            snprintf(cb, sizeof cb,
                     "speed=%d video=%d sound=%d delay=%d audio=%d sub=%d "
                     "shot=%d stop=%d(%.2f->%.2f) play=%d persist=%d theme=%d",
                     speedOk, videoOk, soundOk, delayOk, audioOk, subOk,
                     shotOk, stopOk, beforeStop, afterStop, playOk,
                     persistOk, themeOk);
            all &= check("menu commands change state/settings (stage 2+3)",
                         speedOk && videoOk && soundOk && delayOk && audioOk &&
                         subOk && shotOk && stopOk && playOk && persistOk &&
                         themeOk,
                         cb);
            // v2.0.14 playback core: fine rate, A-B, bookmark, frame
            // step, chapter index logic, help/info text.
            {
                AdjustRate(0.1);
                bool rateOk = std::fabs(g_rate - 1.1) < 0.01 &&
                              ClampRate(9.0) == 4.0 && ClampRate(0.01) == 0.25;
                AdjustRate(-0.1);
                rateOk = rateOk && std::fabs(g_rate - 1.0) < 0.01;
                SeekTo(5.0);
                Sleep(700);
                SetAbPoint(false);
                double abA = g_abA;
                SeekTo(8.0);
                Sleep(700);
                SetAbPoint(true);
                bool abOk = abA > 4.0 && abA < 6.5 && g_abB > 7.0 &&
                            g_abB < 9.5;
                ClearAbLoop();
                abOk = abOk && g_abA < 0 && g_abB < 0;
                g_set.bookmarks.clear();
                AddBookmark();
                bool bmOk = g_set.bookmarks.size() == 1 &&
                            g_set.bookmarks[0].path == file;
                LoadSettings();
                bmOk = bmOk && g_set.bookmarks.size() == 1;
                DeleteCurrentFileBookmarks();
                bmOk = bmOk && g_set.bookmarks.empty();
                std::vector<Chapter> chs = {{0, L"a"}, {10, L"b"}, {20, L"c"}};
                bool chOk = ChapterIndexAt(chs, 0) == 0 &&
                            ChapterIndexAt(chs, 15) == 1 &&
                            ChapterIndexAt(chs, 99) == 2 &&
                            ChapterIndexAt({}, 5) == -1;
                g_mpv.SetProp("pause", "yes");
                SeekTo(10.0);
                Sleep(700);
                double fBefore = g_mpv.GetDouble("time-pos", 0);
                FrameStep(1);
                Sleep(700);
                double fAfter = g_mpv.GetDouble("time-pos", 0);
                bool frameOk = fAfter > fBefore && fAfter < fBefore + 1.0 &&
                               g_mpv.GetFlag("pause", false);
                bool textOk =
                    HotkeyHelpText().find(L"Space") != std::wstring::npos &&
                    HotkeyHelpText().find(L"구간 반복") != std::wstring::npos &&
                    FileInfoText().find(L"파일:") != std::wstring::npos &&
                    FileInfoText().find(L"길이:") != std::wstring::npos;
                char vb[256];
                snprintf(vb, sizeof vb,
                         "rate=%d ab=%d(%.2f) bm=%d ch=%d frame=%d(%.3f->%.3f) text=%d",
                         rateOk, abOk, abA, bmOk, chOk, frameOk, fBefore,
                         fAfter, textOk);
                all &= check("playback core v2.0.14 (ab/frame/rate/bookmark)",
                             rateOk && abOk && bmOk && chOk && frameOk &&
                                 textOk,
                             vb);
            }
            // v2.0.15 video/sound/subtitle: flip/deinterlace/tone/EQ/
            // channel/color preset/style preset/secondary/capture mode.
            {
                HandleMenuCommand(ID_MENU_FLIP_H);
                bool flipOk = g_set.flipH &&
                              g_mpv.GetString("vf").find("hflip") !=
                                  std::string::npos;
                HandleMenuCommand(ID_MENU_FLIP_H);
                flipOk = flipOk && !g_set.flipH;
                HandleMenuCommand(ID_MENU_DEINTERLACE);
                bool deintOk = g_set.deinterlace &&
                               g_mpv.GetFlag("deinterlace", false);
                HandleMenuCommand(ID_MENU_DEINTERLACE);
                HandleMenuCommand(ID_TONE_BASE + 2);
                bool toneOk = g_set.toneMapping == 2 &&
                              g_mpv.GetString("tone-mapping") == "mobius";
                HandleMenuCommand(ID_TONE_BASE + 0);
                HandleMenuCommand(ID_COLOR_PRESET_BASE + 4);  // 흑백
                bool colorOk = g_set.saturation == -100 &&
                               CurrentColorPreset() == 4 &&
                               std::fabs(g_mpv.GetDouble("saturation", 0) +
                                         100) < 0.5;
                HandleMenuCommand(ID_COLOR_PRESET_BASE + 0);
                colorOk = colorOk && CurrentColorPreset() == 0;
                HandleMenuCommand(ID_EQ_BASE + 1);
                bool eqOk = g_set.eqPreset == 1 &&
                            EqFilter(1).find("equalizer=f=60") == 0 &&
                            AudioFilterChain(true).find("loudnorm") !=
                                std::string::npos &&
                            g_mpv.GetString("af").find("equalizer") !=
                                std::string::npos;
                HandleMenuCommand(ID_EQ_BASE + 0);
                HandleMenuCommand(ID_CHANNEL_BASE + 1);
                bool chMixOk = g_set.channelMix == 1 &&
                               ChannelFilter(1).find("pan=mono") == 0 &&
                               ChannelFilter(2).find("c0=c1") !=
                                   std::string::npos;
                HandleMenuCommand(ID_CHANNEL_BASE + 0);
                HandleMenuCommand(ID_SUBSTYLE_BASE + 1);
                bool styleOk = g_set.subFontSize == 75 && g_set.subColor == 1;
                HandleMenuCommand(ID_SUBSTYLE_BASE + 0);
                styleOk = styleOk && g_set.subFontSize == 55 &&
                          g_set.subColor == 0;
                bool secOk = true;
                if (subIdx >= 0) {
                    HandleMenuCommand(ID_SECONDARY_BASE + subIdx);
                    secOk = g_mpv.GetString("secondary-sid") ==
                            std::to_string(subId);
                    HandleMenuCommand(ID_MENU_SECONDARY_OFF);
                    secOk = secOk &&
                            g_mpv.GetString("secondary-sid") == "no";
                }
                std::wstring shot2;
                bool shotOk2 = CaptureScreenshotTo(L"D:\\tmp", shot2, 1);
                if (shotOk2) DeleteFileW(shot2.c_str());
                char vb2[256];
                snprintf(vb2, sizeof vb2,
                         "flip=%d deint=%d tone=%d color=%d eq=%d ch=%d "
                         "style=%d sec=%d shot=%d af=%s",
                         flipOk, deintOk, toneOk, colorOk, eqOk, chMixOk,
                         styleOk, secOk, shotOk2,
                         g_mpv.GetString("af").c_str());
                all &= check("video/sound/subtitle v2.0.15",
                             flipOk && deintOk && toneOk && colorOk && eqOk &&
                                 chMixOk && styleOk && secOk && shotOk2,
                             vb2);
                g_set = Settings();
                SaveSettings();
                ApplyMpvSettings();
            }
            // v2.0.16 playlist/convenience: sort, shuffle logic, m3u8
            // roundtrip, recursive collect, recent cap, running flag.
            {
                auto savedList = g_playlist;
                int savedIndex = g_playIndex;
                g_playlist = {L"D:\\tmp\\ep10.mkv", L"D:\\tmp\\ep2.mkv",
                              L"D:\\tmp\\ep1.mkv"};
                g_playIndex = 0;  // ep10
                bool sortOk = SortPlaylist(false) &&
                              BaseName(g_playlist[0]) == L"ep1.mkv" &&
                              BaseName(g_playlist[1]) == L"ep2.mkv" &&
                              g_playIndex == 2;
                sortOk = sortOk && SortPlaylist(true) &&
                         BaseName(g_playlist[0]) == L"ep10.mkv" &&
                         g_playIndex == 0;
                bool shuffleOk =
                    NextIndexShuffle(0, 3, 0, 0) == 1 &&
                    NextIndexShuffle(0, 3, 0, 1) == 2 &&
                    NextIndexShuffle(2, 3, 1, 0) == 2 &&
                    NextIndexShuffle(0, 1, 0, 5) == -1 &&
                    NextIndexShuffle(0, 1, 2, 5) == 0;
                std::wstring dir = L"D:\\tmp\\easyplayer_selftest_m3u";
                SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
                auto writeBytes = [&](const std::wstring& path) {
                    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0,
                                           nullptr, CREATE_ALWAYS,
                                           FILE_ATTRIBUTE_NORMAL, nullptr);
                    DWORD w = 0;
                    if (f != INVALID_HANDLE_VALUE) {
                        WriteFile(f, "x", 1, &w, nullptr);
                        CloseHandle(f);
                    }
                };
                writeBytes(dir + L"\\a.mkv");
                writeBytes(dir + L"\\b.mp3");
                SHCreateDirectoryExW(nullptr, (dir + L"\\sub").c_str(),
                                     nullptr);
                writeBytes(dir + L"\\sub\\c.mkv");
                g_playlist = {dir + L"\\a.mkv", dir + L"\\b.mp3"};
                std::wstring m3u = dir + L"\\list.m3u8";
                bool m3uOk = SavePlaylistTo(m3u);
                auto parsed = ParsePlaylistFile(m3u);
                m3uOk = m3uOk && parsed.size() == 2 &&
                        parsed[0] == dir + L"\\a.mkv" &&
                        IsPlaylistFile(L"x.M3U8") && !IsPlaylistFile(L"x.mkv");
                auto rec = CollectFolderMediaRecursive(dir);
                bool recOk = rec.size() == 3;
                g_set.recent.clear();
                g_set.recentOn = true;
                for (int i = 0; i < 25; i++)
                    AddRecentFile(L"D:\\tmp\\r" + std::to_wstring(i) +
                                  L".mkv");
                bool recentOk = g_set.recent.size() == 20 &&
                                g_set.recent[0] == L"D:\\tmp\\r24.mkv";
                std::wstring flag = dir + L"\\running.flag";
                ClearRunningFlag(flag);
                bool flagOk = !WasRunningFlag(flag);
                MarkRunningFlag(flag);
                flagOk = flagOk && WasRunningFlag(flag);
                ClearRunningFlag(flag);
                flagOk = flagOk && !WasRunningFlag(flag);
                char vb3[256];
                snprintf(vb3, sizeof vb3,
                         "sort=%d shuffle=%d m3u=%d rec=%d(%zu) recent=%d flag=%d",
                         sortOk, shuffleOk, m3uOk, recOk, rec.size(),
                         recentOk, flagOk);
                all &= check("playlist/convenience v2.0.16",
                             sortOk && shuffleOk && m3uOk && recOk &&
                                 recentOk && flagOk,
                             vb3);
                g_playlist = savedList;
                g_playIndex = savedIndex;
                g_set = Settings();
                SaveSettings();
            }
            DeleteFileW(srt.c_str());
            g_set = Settings();
            SaveSettings();
            ApplyMpvSettings();
            ApplyVolume();
        }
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
                     st.find("\"version\":\"" + WideToUtf8(kAppVersion) + "\"") != std::string::npos &&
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
        // Caption toggle = bubble hide/show; turning on launches
        // Chrome lazily if needed, turning off keeps it running with
        // the bubble hidden. Sound is always native (v2.0.30).
        g_pendingStart = false;  // handshake already covered above
        g_pendingChromeStartPos = -1;
        // Language-change reload is consumed by SyncTick even while
        // the toggle is off (no Chrome running here, so no broadcast).
        g_set.captionOn = false;
        g_captionRestartDueMs = 1;
        SyncTick();
        bool reloadConsumedOff = g_captionRestartDueMs == 0;
        g_set.captionOn = true;
        g_captionRestartDueMs = 1;
        SyncTick();
        all &= check("language-change page reload scheduling",
                     reloadConsumedOff && g_captionRestartDueMs == 0);
        // Lazy launch: captions off must never start Chrome.
        {
            bool decisionOk =
                ShouldLaunchChromeForCaptions(true, false) &&
                !ShouldLaunchChromeForCaptions(true, true) &&
                !ShouldLaunchChromeForCaptions(false, false) &&
                !ShouldLaunchChromeForCaptions(false, true);
            g_set.captionOn = false;
            bool ensureOff = !EnsureChromeForCaptions() &&
                             !g_chromeLaunched && g_chromePid.load() == 0 &&
                             !ChromeRunning();
            // Pref apply while off must not launch Chrome either.
            RequestCaptionPrefApply(CaptionPrefsFromSettings(),
                                    CaptionPrefsFromSettings(), true);
            bool prefSkipped = !g_captionApplyBusy && !g_chromeLaunched &&
                               g_chromePid.load() == 0;
            char lb[160];
            snprintf(lb, sizeof lb,
                     "decision=%d ensureOff=%d prefSkipped=%d launched=%d "
                     "pid=%lu busy=%d settingsOpen=%d",
                     decisionOk ? 1 : 0, ensureOff ? 1 : 0,
                     prefSkipped ? 1 : 0, g_chromeLaunched ? 1 : 0,
                     (unsigned long)g_chromePid.load(),
                     g_captionApplyBusy ? 1 : 0,
                     g_captionSettingsOpen ? 1 : 0);
            all &= check("chrome lazy launch: off never launches (v2.0.30)",
                         decisionOk && ensureOff && prefSkipped, lb);
        }
        std::string page = AudioPageHtml();
        all &= check("audio page has reload but no feed-stop command",
                     page.find("c.cmd === 'reload'") != std::string::npos &&
                     page.find("c.cmd === 'stop'") == std::string::npos);
        // Pref stays armed regardless of the toggle state.
        g_set.captionOn = false;
        bool prefArmed = CaptionPrefsFromSettings().captionOn;
        // Sound is always native, independent of the toggle.
        bool mutedOff = MpvMuted();
        g_set.captionOn = true;
        bool mutedOn = MpvMuted();
        all &= check("caption pref stays on when toggle off", prefArmed);
        all &= check("sound always native (no routing option)",
                     !mutedOff && !mutedOn);
        // Chrome never muted; caption-minimum volume while on,
        // regardless of user volume/mute; 0 while off.
        {
            Settings keep = g_set;
            g_set.captionOn = true;
            g_set.muted = true; g_set.volume = 0.8;
            bool minMuted = !ChromeMuted() &&
                std::fabs(ChromeAudioVolume() - kChromeCaptionVolume) < 1e-9;
            g_set.muted = false; g_set.volume = 0.0;
            bool minVol0 =
                std::fabs(ChromeAudioVolume() - kChromeCaptionVolume) < 1e-9;
            g_set.volume = 1.0;
            bool minVol1 =
                std::fabs(ChromeAudioVolume() - kChromeCaptionVolume) < 1e-9;
            g_set.captionOn = false;
            bool offZero = ChromeAudioVolume() == 0.0 && !ChromeMuted();
            g_set = keep;
            all &= check("chrome caption-minimum volume (never muted)",
                         minMuted && minVol0 && minVol1 && offZero);
        }
        // Bubble identification + hide/show on a fake bubble window
        // (measured identity: Chrome_WidgetWin_1, title 실시간 자막,
        // same process as the ghost window, topmost, no caption).
        WNDCLASSW bc{};
        bc.lpfnWndProc = DefWindowProcW;
        bc.hInstance = GetModuleHandleW(nullptr);
        bc.lpszClassName = L"Chrome_WidgetWin_1";
        RegisterClassW(&bc);  // may already exist; creation decides
        // Exact measured bubble styles (2026-12-21): style 0x16080080,
        // exstyle 0x200109. (A WS_POPUP fake silently drops
        // WS_EX_TRANSPARENT in SetWindowLongPtr; the real bubble
        // style accepts it - verified on the real bubble window.)
        HWND fake = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE |
                WS_EX_NOREDIRECTIONBITMAP,
            L"Chrome_WidgetWin_1", L"실시간 자막",
            0x16080080,
            108, 350, 562, 122, nullptr, nullptr,
            GetModuleHandleW(nullptr), nullptr);
        bool bubbleOk = false;
        std::string bubbleDetail;
        if (fake) {
            DWORD myPid = GetCurrentProcessId();
            bool identified =
                IsCaptionBubbleWindow(fake, nullptr, myPid) &&
                !IsCaptionBubbleWindow(fake, fake, myPid) &&
                !IsCaptionBubbleWindow(fake, nullptr, myPid + 99999);
            LONG_PTR exBefore = GetWindowLongPtrW(fake, GWL_EXSTYLE);
            bool hid = HideCaptionBubble(fake);
            COLORREF key = 0; BYTE alpha = 255; DWORD flags = 0;
            bool layered = GetLayeredWindowAttributes(fake, &key, &alpha,
                                                      &flags) &&
                           (flags & LWA_ALPHA);
            LONG_PTR exHidden = GetWindowLongPtrW(fake, GWL_EXSTYLE);
            bool hidAgain = HideCaptionBubble(fake);  // no-op
            bool shown = ShowCaptionBubble(fake);
            LONG_PTR exAfter = GetWindowLongPtrW(fake, GWL_EXSTYLE);
            bool shownAgain = ShowCaptionBubble(fake);  // no-op
            // WS_EX_TRANSPARENT is not required here: a same-process
            // fake in session 0 drops it (the real bubble keeps it,
            // verified 2026-12-21: exstyle 0x280129 + click-through).
            bubbleOk = identified && hid && layered && alpha == 0 &&
                       (exHidden & WS_EX_LAYERED) && !hidAgain &&
                       shown && exAfter == exBefore && !shownAgain;
            char b[160];
            snprintf(b, sizeof b,
                     "identified=%d hid=%d alpha=%d exHidden=0x%llx "
                     "shown=%d exRestored=%d",
                     identified ? 1 : 0, hid ? 1 : 0, (int)alpha,
                     (unsigned long long)exHidden, shown ? 1 : 0,
                     exAfter == exBefore ? 1 : 0);
            bubbleDetail = b;
            DestroyWindow(fake);
        }
        all &= check("caption bubble identify/hide(alpha0)/show",
                     bubbleOk, bubbleDetail);
        // Dedicated-Chrome identification is by profile path only
        // (v2.0.38): quoted/unquoted user-data-dir, ChromeProfile vs
        // ChromeProfile-<pid> boundary, translate/user profiles and
        // --type= children never match as the caption browser.
        {
            std::wstring prof = L"C:\\Users\\x\\AppData\\Local\\EasyPlayer\\ChromeProfile";
            std::wstring browser = L"\"chrome.exe\" --app=http://127.0.0.1/audio-page"
                L" --user-data-dir=\"" + prof + L"\" --remote-debugging-port=0";
            std::wstring crashpad = L"chrome.exe --type=crashpad-handler"
                L" --user-data-dir=" + prof + L" /prefetch:4";
            std::wstring multi = L"chrome.exe --user-data-dir=\"" + prof +
                                 L"-1234\"";
            std::wstring translate = L"chrome.exe --headless=new"
                L" --user-data-dir=\"C:\\Users\\x\\AppData\\Local\\EasyPlayer\\ChromeTranslateProfile\"";
            std::wstring userChrome = L"chrome.exe --user-data-dir="
                L"\"C:\\Users\\x\\AppData\\Local\\Google\\Chrome\\User Data\"";
            bool idOk =
                IsDedicatedBrowserCmdline(browser, prof) &&
                !IsDedicatedBrowserCmdline(crashpad, prof) &&
                CommandLineMatchesProfile(crashpad, prof) &&
                !IsDedicatedBrowserCmdline(multi, prof) &&
                IsDedicatedBrowserCmdline(multi, prof + L"-1234") &&
                !IsDedicatedBrowserCmdline(translate, prof) &&
                !IsDedicatedBrowserCmdline(userChrome, prof) &&
                ParseUserDataDir(browser) == prof &&
                IsCaptionProfilePath(AppDataDir() + L"\\ChromeProfile") &&
                IsCaptionProfilePath(AppDataDir() + L"\\ChromeProfile-4242") &&
                !IsCaptionProfilePath(AppDataDir() + L"\\ChromeTranslateProfile") &&
                !IsCaptionProfilePath(AppDataDir() + L"\\ChromeProfile-x");
            all &= check("dedicated chrome profile identification (v2.0.38)",
                         idOk);
        }
        // Ghost-all: every audio window of the browser is ghosted,
        // the bubble is left to the toggle (v2.0.38 duplicate window).
        {
            DWORD myPid = GetCurrentProcessId();
            HWND audio1 = CreateWindowExW(
                WS_EX_APPWINDOW | WS_EX_WINDOWEDGE, L"Chrome_WidgetWin_1",
                L"EasyPlayer 음성", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                0, 0, 136, 80, nullptr, nullptr,
                GetModuleHandleW(nullptr), nullptr);
            HWND audio2 = CreateWindowExW(
                WS_EX_APPWINDOW | WS_EX_WINDOWEDGE, L"Chrome_WidgetWin_1",
                L"EasyPlayer 음성", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                200, 0, 136, 80, nullptr, nullptr,
                GetModuleHandleW(nullptr), nullptr);
            HWND bubble2 = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE |
                    WS_EX_NOREDIRECTIONBITMAP,
                L"Chrome_WidgetWin_1", L"실시간 자막", 0x16080080,
                108, 350, 562, 122, nullptr, nullptr,
                GetModuleHandleW(nullptr), nullptr);
            bool ghostOk = false;
            std::string ghostDetail;
            if (audio1 && audio2 && bubble2) {
                DWORD keepPid = g_chromePid.load();
                HWND keepHwnd = g_chromeHwnd.load();
                bool keepSettings = g_captionSettingsOpen.load();
                g_chromePid = myPid;
                g_chromeHwnd = audio1;
                g_captionSettingsOpen = false;
                int fixed = GhostAllChromeWindows();
                auto alphaOf = [](HWND h) {
                    COLORREF key = 0; BYTE a = 255; DWORD f = 0;
                    bool lay = GetLayeredWindowAttributes(h, &key, &a, &f) &&
                               (f & LWA_ALPHA);
                    return lay ? (int)a : -1;
                };
                int fixedAgain = GhostAllChromeWindows();
                ghostOk = fixed >= 2 && alphaOf(audio1) == 0 &&
                          alphaOf(audio2) == 0 && alphaOf(bubble2) != 0 &&
                          fixedAgain == 0;
                char b[160];
                snprintf(b, sizeof b,
                         "fixed=%d again=%d alpha1=%d alpha2=%d bubble=%d",
                         fixed, fixedAgain, alphaOf(audio1), alphaOf(audio2),
                         alphaOf(bubble2));
                ghostDetail = b;
                g_chromePid = keepPid;
                g_chromeHwnd = keepHwnd;
                g_captionSettingsOpen = keepSettings;
            }
            if (audio1) DestroyWindow(audio1);
            if (audio2) DestroyWindow(audio2);
            if (bubble2) DestroyWindow(bubble2);
            all &= check("ghost all audio windows, bubble untouched (v2.0.38)",
                         ghostOk, ghostDetail);
            // Settings open: audio window still ghosted, the settings
            // window itself stays normal (v2.0.38 two-window measure).
            HWND audio3 = CreateWindowExW(
                WS_EX_APPWINDOW | WS_EX_WINDOWEDGE, L"Chrome_WidgetWin_1",
                L"EasyPlayer 음성", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                0, 0, 560, 420, nullptr, nullptr,
                GetModuleHandleW(nullptr), nullptr);
            HWND settingsWin = CreateWindowExW(
                WS_EX_APPWINDOW | WS_EX_WINDOWEDGE, L"Chrome_WidgetWin_1",
                L"설정 - 접근성 - Chrome",
                WS_OVERLAPPEDWINDOW | WS_VISIBLE, 80, 80, 560, 420,
                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            bool settingsOk = false;
            if (audio3 && settingsWin) {
                DWORD keepPid = g_chromePid.load();
                bool keepSettings = g_captionSettingsOpen.load();
                g_chromePid = GetCurrentProcessId();
                g_captionSettingsOpen = true;
                GhostAllChromeWindows();
                auto alphaOf = [](HWND h) {
                    COLORREF key = 0; BYTE a = 255; DWORD f = 0;
                    bool lay = GetLayeredWindowAttributes(h, &key, &a, &f) &&
                               (f & LWA_ALPHA);
                    return lay ? (int)a : -1;
                };
                settingsOk = alphaOf(audio3) == 0 &&
                             alphaOf(settingsWin) != 0 &&
                             FindChromeSettingsWindow() == settingsWin;
                g_chromePid = keepPid;
                g_captionSettingsOpen = keepSettings;
            }
            if (audio3) DestroyWindow(audio3);
            if (settingsWin) DestroyWindow(settingsWin);
            all &= check("settings open: audio ghost, settings normal (v2.0.38)",
                         settingsOk);
        }
    }
    // settings dialog: tab switch keeps values, cancel discards,
    // confirm applies + persists. Dialog is created hidden.
    {
        INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES};
        InitCommonControlsEx(&icc);
        g_set = Settings();
        g_set.skipSec = 10;
        SaveSettings();
        ApplyTheme(0);
        auto visibleBit = [](HWND c) {
            return c && (GetWindowLongPtrW(c, GWL_STYLE) & WS_VISIBLE) != 0;
        };
        HWND dlg = CreateSettingsWindow(nullptr, 0, false);
        DWORD dlgErr = GetLastError();
        long long tabCount = g_setTabList
            ? (long long)SendMessageW(g_setTabList, LB_GETCOUNT, 0, 0) : -1;
        bool created = dlg != nullptr && g_setTabList &&
            tabCount == kSettingsTabCount;
        bool tabSwitch = false, cancelOk = false, confirmOk = false;
        bool noSoundUi = false;
        bool themePreviewOk = false, themeCancelOk = false,
             themeConfirmOk = false;
        if (created) {
            // No Chrome/player sound-routing option in any
            // settings tab (v2.0.30), but the 오디오 출력장치
            // device combo exists on the 소리 tab (v2.0.32).
            {
                std::vector<std::wstring> texts;
                EnumChildWindows(dlg, [](HWND c, LPARAM lp) -> BOOL {
                    wchar_t buf[512] = {};
                    GetWindowTextW(c, buf, 512);
                    if (buf[0])
                        ((std::vector<std::wstring>*)lp)->push_back(buf);
                    return TRUE;
                }, (LPARAM)&texts);
                noSoundUi = !texts.empty() && g_ctl.audioDevice &&
                            SendMessageW(g_ctl.audioDevice,
                                         CB_GETCOUNT, 0, 0) >= 1;
                bool deviceLabel = false;
                for (auto& t : texts) {
                    if (t.find(L"소리 출력") != std::wstring::npos ||
                        t.find(L"크롬에서 소리") != std::wstring::npos)
                        noSoundUi = false;
                    if (t.find(L"오디오 출력장치") != std::wstring::npos)
                        deviceLabel = true;
                }
                noSoundUi = noSoundUi && deviceLabel;
            }
            ShowSettingsTab(2);  // 영상
            bool videoShown = visibleBit(g_ctl.bright) &&
                              !visibleBit(g_ctl.skip);
            SendMessageW(g_ctl.skip, CB_SETCURSEL, 2, 0);      // 30초
            SendMessageW(g_ctl.bright, TBM_SETPOS, TRUE, 33);
            ShowSettingsTab(1);  // 재생
            ShowSettingsTab(2);
            tabSwitch = videoShown &&
                SendMessageW(g_ctl.skip, CB_GETCURSEL, 0, 0) == 2 &&
                SendMessageW(g_ctl.bright, TBM_GETPOS, 0, 0) == 33;
            wchar_t whisperBtnText[128] = {};
            if (g_ctl.whisperBtn)
                GetWindowTextW(g_ctl.whisperBtn, whisperBtnText, 128);
            bool subTrCtlOk =
                std::wstring(whisperBtnText) == L"영상 자막 추출…" &&
                g_ctl.subTrSource &&
                SendMessageW(g_ctl.subTrSource, CB_GETCOUNT, 0, 0) ==
                    kLangCount + 1 &&
                g_ctl.subTranslateBtn != nullptr &&
                g_ctl.whisperModel &&
                SendMessageW(g_ctl.whisperModel, CB_GETCOUNT, 0, 0) ==
                    kWhisperModelCount &&
                g_ctl.whisperLang &&
                SendMessageW(g_ctl.whisperLang, CB_GETCOUNT, 0, 0) ==
                    kLangCount + 1 &&
                g_ctl.whisperDevice &&
                SendMessageW(g_ctl.whisperDevice, CB_GETCOUNT, 0, 0) == 3 &&
                g_ctl.whisperAutoTr != nullptr &&
                g_ctl.whisperBtn != nullptr &&
                g_ctl.whisperModelInfo != nullptr &&
                g_ctl.subFormat &&
                SendMessageW(g_ctl.subFormat, CB_GETCOUNT, 0, 0) == 2 &&
                SendMessageW(g_ctl.subFormat, CB_GETCURSEL, 0, 0) == 0;
            SendMessageW(dlg, WM_COMMAND, SID_CANCEL, 0);
            Settings afterCancel = g_set;
            LoadSettings();
            cancelOk = subTrCtlOk && afterCancel.skipSec == 10 &&
                       afterCancel.brightness == 0 && g_set.skipSec == 10;
            g_set = Settings();
            SaveSettings();
            dlg = CreateSettingsWindow(nullptr, 2, false);
            SendMessageW(g_ctl.skip, CB_SETCURSEL, 2, 0);
            SendMessageW(g_ctl.bright, TBM_SETPOS, TRUE, 33);
            SendMessageW(g_ctl.aspect, CB_SETCURSEL, 1, 0);    // 16:9
            SendMessageW(g_ctl.rotation, CB_SETCURSEL, 1, 0);  // 90도
            SendMessageW(dlg, WM_COMMAND, SID_OK, 0);
            bool applied = g_set.skipSec == 30 && g_set.brightness == 33 &&
                           g_set.aspectMode == 1 && g_set.rotation == 90 &&
                           (!g_mpv.h ||
                            std::fabs(g_mpv.GetDouble("brightness", 0) - 33) < 0.5);
            g_set = Settings();
            LoadSettings();
            confirmOk = applied && g_set.skipSec == 30 &&
                        g_set.brightness == 33 && g_set.aspectMode == 1;
            // Skin tab: picking a theme previews at once but does not
            // save; 취소 reverts, 확인 saves the theme name.
            g_set = Settings();  // dark
            SaveSettings();
            ApplyTheme(0);
            dlg = CreateSettingsWindow(nullptr, 8, false);  // 스킨·화면
            bool comboOk = g_ctl.theme &&
                SendMessageW(g_ctl.theme, CB_GETCOUNT, 0, 0) == kThemeCount &&
                SendMessageW(g_ctl.theme, CB_GETCURSEL, 0, 0) == 0 &&
                g_ctl.iconSet &&
                SendMessageW(g_ctl.iconSet, CB_GETCOUNT, 0, 0) ==
                    kIconSetCount &&
                SendMessageW(g_ctl.iconSet, CB_GETCURSEL, 0, 0) == 0;
            SendMessageW(g_ctl.iconSet, CB_SETCURSEL,
                         IconSetIndexFromName("phosphor"), 0);
            SendMessageW(dlg, WM_COMMAND,
                         MAKEWPARAM(SID_ICONSET, CBN_SELCHANGE), 0);
            SendMessageW(g_ctl.theme, CB_SETCURSEL,
                         ThemeIndexFromName("light"), 0);
            SendMessageW(dlg, WM_COMMAND,
                         MAKEWPARAM(SID_THEME, CBN_SELCHANGE), 0);
            std::string fileText;
            {
                HANDLE f = CreateFileW(SettingsPath().c_str(), GENERIC_READ,
                                       FILE_SHARE_READ, nullptr,
                                       OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
                char buf[8192];
                DWORD got = 0;
                if (f != INVALID_HANDLE_VALUE &&
                    ReadFile(f, buf, sizeof buf, &got, nullptr))
                    fileText.assign(buf, got);
                if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
            }
            themePreviewOk = comboOk &&
                g_themeIndex == ThemeIndexFromName("light") &&
                g_set.theme == "dark" &&
                fileText.find("theme=dark") != std::string::npos &&
                g_iconSetIndex == IconSetIndexFromName("phosphor") &&
                g_set.iconSet == "lucide" &&
                fileText.find("iconSet=lucide") != std::string::npos;
            SendMessageW(dlg, WM_COMMAND, SID_CANCEL, 0);
            themeCancelOk = g_themeIndex == 0 && g_set.theme == "dark" &&
                            g_iconSetIndex == 0 &&
                            g_set.iconSet == "lucide";
            dlg = CreateSettingsWindow(nullptr, 8, false);
            SendMessageW(g_ctl.theme, CB_SETCURSEL,
                         ThemeIndexFromName("blue"), 0);
            SendMessageW(dlg, WM_COMMAND,
                         MAKEWPARAM(SID_THEME, CBN_SELCHANGE), 0);
            SendMessageW(g_ctl.iconSet, CB_SETCURSEL,
                         IconSetIndexFromName("tabler"), 0);
            SendMessageW(dlg, WM_COMMAND,
                         MAKEWPARAM(SID_ICONSET, CBN_SELCHANGE), 0);
            SendMessageW(dlg, WM_COMMAND, SID_OK, 0);
            bool savedBlue = g_set.theme == "blue" &&
                             g_themeIndex == ThemeIndexFromName("blue") &&
                             g_set.iconSet == "tabler" &&
                             g_iconSetIndex ==
                                 IconSetIndexFromName("tabler");
            g_set = Settings();
            LoadSettings();  // startup path: name -> applied theme/set
            themeConfirmOk = savedBlue && g_set.theme == "blue" &&
                             g_themeIndex == ThemeIndexFromName("blue") &&
                             g_set.iconSet == "tabler" &&
                             g_iconSetIndex ==
                                 IconSetIndexFromName("tabler");
            g_set = Settings();
            SaveSettings();
            ApplyTheme(0);
            ApplyIconSet(0);
        }
        char db[192];
        snprintf(db, sizeof db,
                 "created=%d tabSwitch=%d cancel=%d confirm=%d "
                 "themePreview=%d themeCancel=%d themeConfirm=%d dlg=%p "
                 "tabs=%lld err=%lu",
                 created ? 1 : 0, tabSwitch ? 1 : 0, cancelOk ? 1 : 0,
                 confirmOk ? 1 : 0, themePreviewOk ? 1 : 0,
                 themeCancelOk ? 1 : 0, themeConfirmOk ? 1 : 0,
                 (void*)dlg, tabCount, (unsigned long)dlgErr);
        all &= check("settings dialog tabs/cancel/confirm + skin preview",
                     created && tabSwitch && cancelOk && confirmOk &&
                         themePreviewOk && themeCancelOk && themeConfirmOk &&
                         noSoundUi,
                     db);
        g_set = Settings();
        SaveSettings();
        if (g_mpv.h) ApplyMpvSettings();
    }
    // 설정 적용 버튼 (v2.0.36) + 적용 후 창이 메인 뒤로 넘어가던
    // 버그 (v2.0.37, user: "창이 뒤로 넘어가서 닫힌줄알았네"):
    // 적용 applies and keeps the window open IN FRONT of the main
    // window, can be pressed again after another change, 취소
    // discards only what changed after the last 적용, 확인 applies
    // and closes. Z-order is walked for real -- the v2.0.36
    // harness only checked the window still existed, which is
    // how the burying slipped through.
    {
        g_set = Settings();
        g_set.captionOn = false;   // no Chrome launch from apply
        g_set.updateAuto = false;
        SaveSettings();
        WNDCLASSW fc{};
        fc.lpfnWndProc = DefWindowProcW;
        fc.hInstance = GetModuleHandleW(nullptr);
        fc.lpszClassName = L"EasyPlayerSelfTestMain";
        RegisterClassW(&fc);  // may already exist; same proc
        HWND fakeMain = CreateWindowExW(
            0, L"EasyPlayerSelfTestMain", L"main", WS_OVERLAPPEDWINDOW,
            50, 50, 900, 600, nullptr, nullptr,
            GetModuleHandleW(nullptr), nullptr);
        HWND prevMain = g_main;
        g_main = fakeMain;
        ShowWindow(fakeMain, SW_SHOWNOACTIVATE);
        auto aboveMain = [&](HWND w) {
            // Walk the top-level z-order from the top; whichever
            // of the two windows comes first is in front.
            for (HWND cur = GetWindow(w, GW_HWNDFIRST); cur;
                 cur = GetWindow(cur, GW_HWNDNEXT)) {
                if (cur == w) return true;
                if (cur == fakeMain) return false;
            }
            return false;
        };
        auto topmost = [](HWND w) {
            return w && (GetWindowLongPtrW(w, GWL_EXSTYLE) &
                         WS_EX_TOPMOST) != 0;
        };
        bool applyOk = false, reapplyOk = false, cancelOk2 = false;
        bool okCloseOk = false, topOk = false;
        HWND dlg = CreateSettingsWindow(fakeMain, 1, true);  // 재생
        if (dlg && fakeMain) {
            RaiseSettingsWindow(dlg);
            bool frontAtOpen = aboveMain(dlg);
            SendMessageW(g_ctl.skip, CB_SETCURSEL, 2, 0);  // 30초
            SendMessageW(dlg, WM_COMMAND, SID_APPLY, 0);
            applyOk = frontAtOpen && IsWindow(dlg) &&
                      g_settingsWnd == dlg && g_set.skipSec == 30 &&
                      aboveMain(dlg);
            SendMessageW(g_ctl.skip, CB_SETCURSEL, 0, 0);  // 5초
            SendMessageW(dlg, WM_COMMAND, SID_APPLY, 0);
            reapplyOk = IsWindow(dlg) && g_set.skipSec == 5 &&
                        aboveMain(dlg);
            SendMessageW(g_ctl.skip, CB_SETCURSEL, 2, 0);  // discard
            SendMessageW(dlg, WM_COMMAND, SID_CANCEL, 0);
            cancelOk2 = !g_settingsWnd && g_set.skipSec == 5;
            dlg = CreateSettingsWindow(fakeMain, 1, true);
            if (dlg) {
                RaiseSettingsWindow(dlg);
                SendMessageW(g_ctl.skip, CB_SETCURSEL, 2, 0);
                SendMessageW(dlg, WM_COMMAND, SID_OK, 0);
                okCloseOk = !g_settingsWnd && g_set.skipSec == 30;
            }
            // 항상 위에 켜고 적용: main becomes topmost, settings
            // must stay in front of it; 끄고 적용하면 둘 다
            // topmost가 풀리고 설정창이 앞에 남는다.
            dlg = CreateSettingsWindow(fakeMain, 8, true);  // 스킨·화면
            if (dlg && g_ctl.alwaysTop) {
                RaiseSettingsWindow(dlg);
                SendMessageW(g_ctl.alwaysTop, BM_SETCHECK,
                             BST_CHECKED, 0);
                SendMessageW(dlg, WM_COMMAND, SID_APPLY, 0);
                bool onOk = IsWindow(dlg) && g_set.alwaysOnTop &&
                            topmost(fakeMain) && aboveMain(dlg);
                SendMessageW(g_ctl.alwaysTop, BM_SETCHECK,
                             BST_UNCHECKED, 0);
                SendMessageW(dlg, WM_COMMAND, SID_APPLY, 0);
                bool offOk = IsWindow(dlg) && !g_set.alwaysOnTop &&
                             !topmost(fakeMain) && !topmost(dlg) &&
                             aboveMain(dlg);
                topOk = onOk && offOk;
                SendMessageW(dlg, WM_COMMAND, SID_CANCEL, 0);
            }
        }
        char ab[160];
        snprintf(ab, sizeof ab,
                 "apply=%d reapply=%d cancel=%d okClose=%d topmost=%d",
                 applyOk ? 1 : 0, reapplyOk ? 1 : 0, cancelOk2 ? 1 : 0,
                 okCloseOk ? 1 : 0, topOk ? 1 : 0);
        all &= check("settings apply keeps window open in front of main (v2.0.37)",
                     applyOk && reapplyOk && cancelOk2 && okCloseOk &&
                         topOk,
                     ab);
        g_main = prevMain;
        if (fakeMain) DestroyWindow(fakeMain);
        g_set = Settings();
        SaveSettings();
        ApplyTheme(0);
        ApplyIconSet(0);
    }
    // modeless progress + settings (v2.0.18): starting a job returns
    // at once, the main window stays enabled, focus is not stolen to
    // the cancel button, X hides without cancelling, the window can
    // be reopened, settings opens during a job without disabling
    // main, and completion is reported in the window (no modal box).
    {
        g_set = Settings();
        SaveSettings();
        static bool fakeReg = false;
        if (!fakeReg) {
            fakeReg = true;
            WNDCLASSW fc{};
            fc.lpfnWndProc = DefWindowProcW;
            fc.hInstance = GetModuleHandleW(nullptr);
            fc.lpszClassName = L"EasyPlayerSelfTestMain";
            RegisterClassW(&fc);
        }
        HWND fakeMain = CreateWindowExW(
            0, L"EasyPlayerSelfTestMain", L"main", WS_OVERLAPPEDWINDOW,
            50, 50, 900, 600, nullptr, nullptr,
            GetModuleHandleW(nullptr), nullptr);
        HWND prevMain = g_main;
        g_main = fakeMain;
        ShowWindow(fakeMain, SW_SHOWNOACTIVATE);
        SetFocus(fakeMain);
        auto pump = [&](int ms) {
            long long end = NowMs() + ms;
            MSG m;
            while (NowMs() < end) {
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                    HWND dlg = nullptr;
                    if (g_progressWnd && IsWindow(g_progressWnd) &&
                        (m.hwnd == g_progressWnd ||
                         IsChild(g_progressWnd, m.hwnd)))
                        dlg = g_progressWnd;
                    else if (g_settingsWnd && IsWindow(g_settingsWnd) &&
                             (m.hwnd == g_settingsWnd ||
                              IsChild(g_settingsWnd, m.hwnd)))
                        dlg = g_settingsWnd;
                    if (dlg && IsDialogMessageW(dlg, &m)) continue;
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
                Sleep(10);
            }
        };
        long long t0 = NowMs();
        bool started = StartSubTranslateDialog(
            fakeMain, L"selftest 번역",
            [](SubTranslateJob& job) {
                for (int i = 0; i < 600 && !job.cancel; i++) Sleep(10);
                return std::wstring(L"selftest 중단");
            });
        long long startMs = NowMs() - t0;
        pump(200);
        bool running = g_subTranslating && g_progressWnd &&
                       IsWindow(g_progressWnd);
        bool mainEnabled = IsWindowEnabled(fakeMain) != FALSE;
        bool focusKept = GetFocus() == fakeMain;
        bool unowned = g_progressWnd &&
                       GetWindow(g_progressWnd, GW_OWNER) == nullptr;
        bool minimizeBox =
            g_progressWnd &&
            (GetWindowLongPtrW(g_progressWnd, GWL_STYLE) &
             WS_MINIMIZEBOX) != 0;
        // Session 0 has no visible desktop, so IsWindowVisible is
        // always false there; check the WS_VISIBLE style bit.
        auto visBit = [](HWND w) {
            return w &&
                   (GetWindowLongPtrW(w, GWL_STYLE) & WS_VISIBLE) != 0;
        };
        if (g_progressWnd) SendMessageW(g_progressWnd, WM_CLOSE, 0, 0);
        pump(100);
        bool hiddenContinues = g_progressWnd && !visBit(g_progressWnd) &&
                               g_subTranslating;
        ShowProgressWindow();
        pump(100);
        bool reopened = g_progressWnd && visBit(g_progressWnd);
        OpenSettingsDialog(5);
        pump(200);
        bool settingsOk = g_settingsOpen && g_settingsWnd &&
                          IsWindowEnabled(fakeMain) && g_subTranslating;
        if (g_settingsWnd) SendMessageW(g_settingsWnd, WM_CLOSE, 0, 0);
        pump(100);
        bool settingsClosed = !g_settingsOpen && IsWindowEnabled(fakeMain);
        if (g_progressWnd)
            SendMessageW(g_progressWnd, WM_COMMAND, IDCANCEL, 0);
        for (int i = 0; i < 50 && g_subTranslating; i++) pump(100);
        bool finishedSummary = !g_subTranslating && g_progressWnd &&
                               g_subUi && g_subUi->summaryShown;
        if (g_progressWnd)
            SendMessageW(g_progressWnd, WM_COMMAND, IDCANCEL, 0);
        pump(100);
        bool closed = !g_progressWnd;
        // Whisper window with a missing file (only when a model is
        // already downloaded, so the test never downloads one).
        bool whisperOk = true;
        std::string whisperNote = "skipped(no model)";
        for (int i = 0; i < kWhisperModelCount; i++) {
            if (!WhisperModelDownloaded(kWhisperModels[i])) continue;
            g_set.whisperModel = kWhisperModels[i].id;
            whisperNote = kWhisperModels[i].id;
            // Single entry (v2.0.26): opening preselects the playing
            // file and stays idle until 추출 시작 is pressed.
            std::wstring savedFile;
            bool savedHasFile2;
            {
                std::lock_guard<std::mutex> lk(g_st.mu);
                savedFile = g_st.file;
                savedHasFile2 = g_st.hasFile;
                g_st.file =
                    L"D:\\tmp\\easyplayer_selftest_missing.mkv";
                g_st.hasFile = true;
            }
            OpenWhisperWindow(fakeMain);
            pump(200);
            wchar_t idleFileText[256] = {};
            wchar_t startText[64] = {};
            if (g_whisperUi && g_whisperUi->fileEdit)
                GetWindowTextW(g_whisperUi->fileEdit, idleFileText, 256);
            if (g_whisperUi && g_whisperUi->startBtn)
                GetWindowTextW(g_whisperUi->startBtn, startText, 64);
            bool idleOk =
                g_progressWnd && g_whisperUi && !g_whisperRunning &&
                g_whisperUi->files.size() == 1 &&
                g_whisperUi->files[0].find(L"missing.mkv") !=
                    std::wstring::npos &&
                std::wstring(idleFileText).find(L"missing.mkv") !=
                    std::wstring::npos &&
                std::wstring(startText) == L"추출 시작" &&
                IsWindowEnabled(g_whisperUi->startBtn) &&
                IsWindowEnabled(g_whisperUi->pickBtn) &&
                SendMessageW(g_whisperUi->modelCombo, CB_GETCOUNT, 0,
                             0) == kWhisperModelCount &&
                SendMessageW(g_whisperUi->langCombo, CB_GETCURSEL, 0,
                             0) == 0 &&  // 자동인식 기본값
                SendMessageW(g_whisperUi->deviceCombo, CB_GETCOUNT, 0,
                             0) == 3 &&
                SendMessageW(g_whisperUi->formatCombo, CB_GETCOUNT, 0,
                             0) == 2;
            if (g_progressWnd)
                SendMessageW(g_progressWnd, WM_COMMAND,
                             ID_WHISPER_START, 0);
            {
                std::lock_guard<std::mutex> lk(g_st.mu);
                g_st.file = savedFile;
                g_st.hasFile = savedHasFile2;
            }
            pump(200);
            bool wStarted = idleOk && g_progressWnd != nullptr;
            for (int j = 0; j < 100 && g_whisperRunning; j++) pump(100);
            bool wDone = !g_whisperRunning && g_whisperUi &&
                         g_whisperUi->summaryShown &&
                         IsWindowEnabled(fakeMain);
            // Rerun from the same window (v2.0.25): controls back on,
            // change format to SRT + other file, press 다시 추출.
            bool rerunOk = false;
            if (wDone && g_whisperUi->startBtn &&
                IsWindowEnabled(g_whisperUi->startBtn) &&
                IsWindowEnabled(g_whisperUi->pickBtn) &&
                IsWindowEnabled(g_whisperUi->modelCombo) &&
                IsWindowEnabled(g_whisperUi->langCombo)) {
                SendMessageW(g_whisperUi->formatCombo, CB_SETCURSEL, 1, 0);
                SendMessageW(g_whisperUi->langCombo, CB_SETCURSEL, 0, 0);
                g_whisperUi->files = {
                    L"D:\\tmp\\easyplayer_selftest_missing2.mkv"};
                WhisperUiRefreshFiles(*g_whisperUi);
                wchar_t fileText[256] = {};
                GetWindowTextW(g_whisperUi->fileEdit, fileText, 256);
                SendMessageW(g_progressWnd, WM_COMMAND, ID_WHISPER_START,
                             0);
                pump(200);
                for (int j = 0; j < 100 && g_whisperRunning; j++)
                    pump(100);
                std::wstring logText;
                if (g_whisperUi->logEdit) {
                    int len = GetWindowTextLengthW(g_whisperUi->logEdit);
                    std::vector<wchar_t> buf(len + 1, 0);
                    GetWindowTextW(g_whisperUi->logEdit, buf.data(),
                                   len + 1);
                    logText = buf.data();
                }
                // Layout: every rerun control inside the client area,
                // start/cancel side by side without overlap.
                RECT client{};
                GetClientRect(g_progressWnd, &client);
                auto inside = [&](HWND c) {
                    RECT r{};
                    if (!c || !GetWindowRect(c, &r)) return false;
                    POINT a{r.left, r.top}, b{r.right, r.bottom};
                    ScreenToClient(g_progressWnd, &a);
                    ScreenToClient(g_progressWnd, &b);
                    return a.x >= 0 && a.y >= 0 && b.x <= client.right &&
                           b.y <= client.bottom && b.x > a.x && b.y > a.y;
                };
                RECT startR{}, cancelR{};
                GetWindowRect(g_whisperUi->startBtn, &startR);
                GetWindowRect(g_whisperUi->cancelBtn, &cancelR);
                bool layoutOk =
                    inside(g_whisperUi->fileEdit) &&
                    inside(g_whisperUi->pickBtn) &&
                    inside(g_whisperUi->playingBtn) &&
                    inside(g_whisperUi->modelCombo) &&
                    inside(g_whisperUi->langCombo) &&
                    inside(g_whisperUi->deviceCombo) &&
                    inside(g_whisperUi->formatCombo) &&
                    inside(g_whisperUi->autoTrCheck) &&
                    inside(g_whisperUi->clearLogCheck) &&
                    inside(g_whisperUi->logEdit) &&
                    inside(g_whisperUi->startBtn) &&
                    inside(g_whisperUi->cancelBtn) &&
                    startR.right <= cancelR.left;
                rerunOk = layoutOk && !g_whisperRunning &&
                          g_whisperUi->summaryShown &&
                          g_whisperUi->runCount == 2 &&
                          g_set.subFileFormat == "srt" &&
                          std::wstring(fileText).find(L"missing2") !=
                              std::wstring::npos &&
                          logText.find(L"2회차") != std::wstring::npos;
            }
            if (g_progressWnd) SendMessageW(g_progressWnd, WM_CLOSE, 0, 0);
            pump(100);
            bool closedAfterRerun = !g_progressWnd;
            // No file playing: window opens in file-pick state.
            bool noFileIdleOk = false;
            {
                bool savedHasFile3;
                {
                    std::lock_guard<std::mutex> lk(g_st.mu);
                    savedHasFile3 = g_st.hasFile;
                    g_st.hasFile = false;
                }
                OpenWhisperWindow(fakeMain);
                pump(200);
                noFileIdleOk =
                    g_progressWnd && g_whisperUi && !g_whisperRunning &&
                    g_whisperUi->files.empty() &&
                    !IsWindowEnabled(g_whisperUi->startBtn) &&
                    IsWindowEnabled(g_whisperUi->pickBtn);
                if (g_progressWnd)
                    SendMessageW(g_progressWnd, WM_COMMAND, IDCANCEL, 0);
                pump(100);
                noFileIdleOk = noFileIdleOk && !g_progressWnd;
                std::lock_guard<std::mutex> lk(g_st.mu);
                g_st.hasFile = savedHasFile3;
            }
            whisperOk = wStarted && wDone && rerunOk &&
                        closedAfterRerun && noFileIdleOk;
            whisperNote += rerunOk ? "+rerun" : "+rerunFAIL";
            whisperNote += noFileIdleOk ? "+idle" : "+idleFAIL";
            break;
        }
        // Batch window with a missing subtitle file.
        StartBatchTranslate(fakeMain,
                            {L"D:\\tmp\\easyplayer_selftest_missing.srt"});
        for (int i = 0; i < 100 && g_subTranslating; i++) pump(100);
        bool batchDone = !g_subTranslating && g_batchUi &&
                         g_batchUi->summaryShown &&
                         IsWindowEnabled(fakeMain);
        if (g_progressWnd) SendMessageW(g_progressWnd, WM_CLOSE, 0, 0);
        pump(100);
        bool batchClosed = !g_progressWnd;
        // Real extraction (tiny model) + settings open at the same
        // time: pause/seek/rate/menu/file-switch must all work and
        // the extraction must still finish and save its .smi.
        bool liveOk = true;
        std::string liveNote = "skipped(no tiny/file)";
        if (!file.empty() &&
            WhisperModelDownloaded(WhisperModelById("tiny"))) {
            std::wstring dir = L"D:\\tmp\\easyplayer_selftest_modeless";
            SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
            std::wstring copy = dir + L"\\movie.mkv";
            CopyFileW(file.c_str(), copy.c_str(), FALSE);
            DeleteFileW((dir + L"\\movie.smi").c_str());
            g_set.whisperModel = "tiny";
            g_set.whisperLang = "auto";
            g_set.subFileFormat = "smi";
            StartWhisperForFiles(fakeMain, {copy});
            pump(300);
            bool extracting = g_whisperRunning && g_progressWnd;
            OpenSettingsDialog(5);
            pump(200);
            bool bothOpen = extracting && g_settingsOpen &&
                            IsWindowEnabled(fakeMain);
            bool paused0 = g_mpv.GetFlag("pause", false);
            TogglePlay();
            pump(300);
            bool pauseToggled =
                g_mpv.GetFlag("pause", false) != paused0;
            g_mpv.SetProp("pause", "yes");
            SeekTo(7.0);
            pump(600);
            double pos = g_mpv.GetDouble("time-pos", 0);
            bool seekOk = pos > 6.0 && pos < 8.5;
            SetRate(1.5);
            pump(200);
            bool rateOk =
                std::fabs(g_mpv.GetDouble("speed", 0) - 1.5) < 0.01;
            HMENU menu = BuildContextMenu();
            bool menuOk = menu && GetMenuItemCount(menu) > 5;
            if (menu) DestroyMenu(menu);
            LoadFiles({file});
            pump(1200);
            std::wstring nowFile;
            {
                std::lock_guard<std::mutex> lk(g_st.mu);
                nowFile = g_st.file;
            }
            bool switchOk = nowFile == file &&
                            g_mpv.GetDouble("duration", 0) > 0;
            if (g_settingsWnd) SendMessageW(g_settingsWnd, WM_CLOSE, 0, 0);
            pump(100);
            for (int i = 0; i < 1200 && g_whisperRunning; i++) pump(100);
            // The selftest sample has no speech (tone), so with VAD
            // (v2.0.25) extraction correctly ends with a no-speech
            // failure and NO subtitle file instead of a hallucinated
            // one. Accept either a saved file (speech sample) or that
            // clean failure; real-speech extraction is verified with
            // ko/ja/en samples outside selftest.
            bool savedOk = FileExists(dir + L"\\movie.smi");
            bool noSpeechOk = !savedOk && g_whisperUi &&
                              g_whisperUi->results.size() == 1 &&
                              g_whisperUi->results[0].state == 3;
            bool doneOk = !g_whisperRunning && g_whisperUi &&
                          g_whisperUi->summaryShown &&
                          (savedOk || noSpeechOk);
            if (g_progressWnd) SendMessageW(g_progressWnd, WM_CLOSE, 0, 0);
            pump(100);
            liveOk = bothOpen && pauseToggled && seekOk && rateOk &&
                     menuOk && switchOk && doneOk && !g_progressWnd;
            char lb[256];
            snprintf(lb, sizeof lb,
                     "both=%d pause=%d seek=%d(%.2f) rate=%d menu=%d "
                     "switch=%d done=%d",
                     bothOpen ? 1 : 0, pauseToggled ? 1 : 0,
                     seekOk ? 1 : 0, pos, rateOk ? 1 : 0, menuOk ? 1 : 0,
                     switchOk ? 1 : 0, doneOk ? 1 : 0);
            liveNote = lb;
            SetRate(1.0);
        }
        g_main = prevMain;
        DestroyWindow(fakeMain);
        g_set = Settings();
        SaveSettings();
        char db[320];
        snprintf(db, sizeof db,
                 "startMs=%lld running=%d mainEnabled=%d focusKept=%d "
                 "unowned=%d minimize=%d hiddenContinues=%d reopened=%d "
                 "settings=%d/%d summary=%d closed=%d whisper=%d(%s) "
                 "batch=%d/%d",
                 startMs, running ? 1 : 0, mainEnabled ? 1 : 0,
                 focusKept ? 1 : 0, unowned ? 1 : 0, minimizeBox ? 1 : 0,
                 hiddenContinues ? 1 : 0, reopened ? 1 : 0,
                 settingsOk ? 1 : 0, settingsClosed ? 1 : 0,
                 finishedSummary ? 1 : 0, closed ? 1 : 0,
                 whisperOk ? 1 : 0, whisperNote.c_str(),
                 batchDone ? 1 : 0, batchClosed ? 1 : 0);
        // liveNote appended via a second check below
        all &= check("modeless progress/settings (v2.0.18)",
                     started && startMs < 1000 && running && mainEnabled &&
                         focusKept && unowned && minimizeBox &&
                         hiddenContinues && reopened && settingsOk &&
                         settingsClosed && finishedSummary && closed &&
                         whisperOk && batchDone && batchClosed,
                     db);
        all &= check("settings+extraction live playback ops", liveOk,
                     liveNote);
    }
    {
        // v2.0.27: subtitle editor top-level/sync/align/dblclick,
        // editor z-order, video drag-move, slider ghost + click
        // position, vector bar icons.
        bool unitOk =
            SubSyncAlignMs(4000, 6.25) == 2250 &&
            SubSyncAlignMs(1000, 500.0) == kSubDelayLimitMs &&
            SubSyncAlignMs(500000, 0.0) == -kSubDelayLimitMs &&
            std::fabs(CueEffectiveSec(1000, 2250) - 3.25) < 0.001 &&
            std::fabs(SliderFracFromX(50, 0, 100) - 0.5) < 0.001 &&
            SliderFracFromX(-10, 0, 100) == 0 &&
            SliderFracFromX(200, 0, 100) == 1;
        // Icons: every glyph of every set inks a similar optical
        // box at 96/144/192 DPI (v2.0.31; hand-drawn glyphs gone).
        bool iconOk = true;
        std::string iconDetail;
        {
            BarIcon icons[] = {ICON_OPEN, ICON_PLAY, ICON_PAUSE,
                               ICON_BACK, ICON_FWD, ICON_SPEED,
                               ICON_AUDIO, ICON_CC, ICON_TRANSLATE,
                               ICON_PLAYLIST, ICON_SPEAKER, ICON_MUTED,
                               ICON_UPDATE, ICON_FULL, ICON_SETTINGS};
            int savedSet = g_iconSetIndex;
            for (int setIdx = 0; setIdx < kIconSetCount; setIdx++) {
              g_iconSetIndex = setIdx;
              for (BarIcon ic : icons) {
              for (int dpi : {96, 144, 192}) {
                int W = DpiScale(72, dpi), H = DpiScale(64, dpi);
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = W;
                bi.bmiHeader.biHeight = -H;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                HDC dc = CreateCompatibleDC(nullptr);
                HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS,
                                               &bits, nullptr, 0);
                HGDIOBJ old = SelectObject(dc, bmp);
                RECT rc{0, 0, W, H};
                HBRUSH bg = CreateSolidBrush(RGB(0, 0, 0));
                FillRect(dc, &rc, bg);
                DeleteObject(bg);
                DrawBarIcon(dc, rc, ic, RGB(255, 255, 255), dpi);
                int ink = 0, minX = W, maxX = -1, minY = H, maxY = -1;
                for (int y = 0; y < H; y++)
                    for (int x = 0; x < W; x++) {
                        unsigned char* b = (unsigned char*)bits +
                                           ((size_t)y * W + x) * 4;
                        if (b[0] > 100) {
                            ink++;
                            minX = std::min(minX, x);
                            maxX = std::max(maxX, x);
                            minY = std::min(minY, y);
                            maxY = std::max(maxY, y);
                        }
                    }
                int bw = maxX - minX + 1, bh = maxY - minY + 1;
                // Glyph ink centers vary by design (e.g. Phosphor
                // translate is top-heavy); the box itself is exact.
                int tol = std::max(4, DpiScale(5, dpi));
                iconOk = iconOk && ink > 30 &&
                         bw >= DpiScale(10, dpi) &&
                         bw <= DpiScale(26, dpi) &&
                         bh >= DpiScale(7, dpi) &&
                         bh <= DpiScale(26, dpi) &&
                         std::abs((minX + maxX) / 2 - W / 2) <= tol &&
                         std::abs((minY + maxY) / 2 - H / 2) <= tol;
                if (dpi == 96 && setIdx == 0) {
                    char ib[64];
                    snprintf(ib, sizeof ib, "%s:%dx%d/%d ",
                             CurrentIconSet().glyphs[(int)ic - 1].name,
                             bw, bh, ink);
                    iconDetail += ib;
                }
                if (ink <= 30 || bw < DpiScale(10, dpi) ||
                    bw > DpiScale(26, dpi) || bh < DpiScale(7, dpi) ||
                    bh > DpiScale(26, dpi) ||
                    std::abs((minX + maxX) / 2 - W / 2) > tol ||
                    std::abs((minY + maxY) / 2 - H / 2) > tol) {
                    char ib[96];
                    snprintf(ib, sizeof ib,
                             "BAD %s/%s@%d:%dx%d/%d c=%d,%d ",
                             CurrentIconSet().id,
                             CurrentIconSet().glyphs[(int)ic - 1].name,
                             dpi, bw, bh, ink,
                             (minX + maxX) / 2 - W / 2,
                             (minY + maxY) / 2 - H / 2);
                    iconDetail += ib;
                }
                SelectObject(dc, old);
                DeleteObject(bmp);
                DeleteDC(dc);
              }
              }
            }
            g_iconSetIndex = savedSet;
            // Menu switch applies + saves at once; settings combo
            // preview/확인/취소 share the theme contract (tested
            // with the skin tab below via g_ctl.iconSet count).
            HandleMenuCommand(ID_ICONSET_BASE + 2);
            bool switchOk = g_set.iconSet == "fluent" &&
                            g_iconSetIndex == 2;
            HandleMenuCommand(ID_ICONSET_BASE + 0);
            switchOk = switchOk && g_set.iconSet == "lucide" &&
                       g_iconSetIndex == 0 &&
                       IconSetIndexFromName("nope") == 0 &&
                       kIconSetCount == 4;
            iconOk = iconOk && switchOk;
            if (!switchOk) iconDetail += "BAD switch ";
            // Icon sheet capture: 4 sets x 15 glyphs, dark+light.
            {
                const int cell = 64, cols = 15;
                const int W = cols * cell;
                const int H = kIconSetCount * 2 * cell;
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = W;
                bi.bmiHeader.biHeight = -H;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                HDC dc = CreateCompatibleDC(nullptr);
                HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS,
                                               &bits, nullptr, 0);
                HGDIOBJ old = SelectObject(dc, bmp);
                for (int setIdx = 0; setIdx < kIconSetCount; setIdx++) {
                    g_iconSetIndex = setIdx;
                    for (int theme = 0; theme < 2; theme++) {
                        int y0 = (setIdx * 2 + theme) * cell;
                        RECT band{0, y0, W, y0 + cell};
                        HBRUSH bg = CreateSolidBrush(
                            theme ? RGB(243, 245, 248)
                                  : RGB(27, 30, 36));
                        FillRect(dc, &band, bg);
                        DeleteObject(bg);
                        COLORREF fg = theme ? RGB(27, 32, 40)
                                            : RGB(238, 241, 245);
                        for (int i = 0; i < 15; i++) {
                            RECT rc{i * cell, y0, (i + 1) * cell,
                                    y0 + cell};
                            DrawBarIcon(dc, rc, icons[i], fg, 192);
                        }
                    }
                }
                g_iconSetIndex = savedSet;
                HANDLE f = CreateFileW(
                    L"D:\\tmp\\easyplayer_icon_sets.bmp",
                    GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
                if (f != INVALID_HANDLE_VALUE) {
                    BITMAPFILEHEADER fh{};
                    fh.bfType = 0x4D42;
                    fh.bfOffBits =
                        sizeof(fh) + sizeof(BITMAPINFOHEADER);
                    fh.bfSize = fh.bfOffBits + (DWORD)(W * H * 4);
                    DWORD wr = 0;
                    WriteFile(f, &fh, sizeof(fh), &wr, nullptr);
                    WriteFile(f, &bi.bmiHeader,
                              sizeof(BITMAPINFOHEADER), &wr, nullptr);
                    WriteFile(f, bits, (DWORD)(W * H * 4), &wr,
                              nullptr);
                    CloseHandle(f);
                }
                SelectObject(dc, old);
                DeleteObject(bmp);
                DeleteDC(dc);
            }
        }
        // Slider ghost: drawing at 80% over a previous 20% frame (no
        // clear in between) must equal a fresh 80% frame pixel for
        // pixel -- the whole rect is repainted every time.
        bool ghostOk = true;
        {
            int W = 400, H = 27;
            auto render = [&](double frac, void** bitsOut, HDC& dcOut,
                              HBITMAP& bmpOut, HGDIOBJ& oldOut) {
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = W;
                bi.bmiHeader.biHeight = -H;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                dcOut = CreateCompatibleDC(nullptr);
                bmpOut = CreateDIBSection(dcOut, &bi, DIB_RGB_COLORS,
                                          bitsOut, nullptr, 0);
                oldOut = SelectObject(dcOut, bmpOut);
                RECT rc{0, 0, W, H};
                RECT channel{10, H / 2 - 2, 390, H / 2 + 2};
                int cx = 15 + (int)(370 * frac);
                RECT thumb{cx - 5, H / 2 - 10, cx + 6, H / 2 + 10};
                DrawSliderBar(dcOut, rc, channel, thumb, frac,
                              kThemes[0], 96, true, false);
            };
            void *bitsA = nullptr, *bitsB = nullptr;
            HDC dcA = nullptr, dcB = nullptr;
            HBITMAP bmpA = nullptr, bmpB = nullptr;
            HGDIOBJ oldA = nullptr, oldB = nullptr;
            render(0.2, &bitsA, dcA, bmpA, oldA);
            // redraw over the old frame at the new position
            {
                RECT rc{0, 0, W, H};
                RECT channel{10, H / 2 - 2, 390, H / 2 + 2};
                int cx = 15 + (int)(370 * 0.8);
                RECT thumb{cx - 5, H / 2 - 10, cx + 6, H / 2 + 10};
                DrawSliderBar(dcA, rc, channel, thumb, 0.8, kThemes[0],
                              96, true, false);
            }
            render(0.8, &bitsB, dcB, bmpB, oldB);
            ghostOk = memcmp(bitsA, bitsB, (size_t)W * H * 4) == 0;
            SelectObject(dcA, oldA);
            SelectObject(dcB, oldB);
            DeleteObject(bmpA);
            DeleteObject(bmpB);
            DeleteDC(dcA);
            DeleteDC(dcB);
        }
        // Window-level: fake main + video child + slider + editor.
        HWND fakeMain = CreateWindowExW(
            0, L"EasyPlayerSelfTestMain", L"main27", WS_OVERLAPPEDWINDOW,
            100, 100, 900, 600, nullptr, nullptr,
            GetModuleHandleW(nullptr), nullptr);
        HWND prevMain = g_main;
        g_main = fakeMain;
        ShowWindow(fakeMain, SW_SHOWNOACTIVATE);
        auto pump = [&](int ms) {
            long long end = NowMs() + ms;
            MSG m;
            while (NowMs() < end) {
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
                Sleep(10);
            }
        };
        auto zAbove = [&](HWND a, HWND b) {
            // true when a is above b in the top-level z-order
            for (HWND w = GetTopWindow(nullptr); w;
                 w = GetWindow(w, GW_HWNDNEXT)) {
                if (w == a) return true;
                if (w == b) return false;
            }
            return false;
        };
        // Slider click mapping + whole-control invalidation.
        bool clickOk = false, invalOk = false;
        std::string clickDetail;
        {
            INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES};
            InitCommonControlsEx(&icc);
            HWND slider = CreateWindowExW(
                0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ,
                10, 10, 400, 27, fakeMain, (HMENU)(intptr_t)9901,
                GetModuleHandleW(nullptr), nullptr);
            SendMessageW(slider, TBM_SETRANGE, TRUE, MAKELPARAM(0, 1000));
            g_subclassed[slider] = (WNDPROC)SetWindowLongPtrW(
                slider, GWLP_WNDPROC, (LONG_PTR)SliderProc);
            ShowWindow(slider, SW_SHOW);
            UpdateWindow(slider);
            RECT channel{}, thumb{}, client{};
            SendMessageW(slider, TBM_GETCHANNELRECT, 0, (LPARAM)&channel);
            SendMessageW(slider, TBM_GETTHUMBRECT, 0, (LPARAM)&thumb);
            GetClientRect(slider, &client);
            int travelL = 0, travelR = 0;
            SliderTravel(client, channel, thumb, g_dpi, travelL, travelR);
            clickOk = true;
            for (double f : {0.1, 0.5, 0.9, 0.0, 1.0}) {
                int x = travelL + (int)((travelR - travelL) * f);
                SendMessageW(slider, WM_LBUTTONDOWN, MK_LBUTTON,
                             MAKELPARAM(x, 13));
                long pos = (long)SendMessageW(slider, TBM_GETPOS, 0, 0);
                long want = (long)llround(f * 1000);
                clickOk = clickOk && std::labs(pos - want) <= 2;
                char cb[64];
                snprintf(cb, sizeof cb, "%.0f%%->%ld ", f * 100, pos);
                clickDetail += cb;
                // drag to 90% from wherever, pointer-exact
                int x90 = travelL + (int)((travelR - travelL) * 0.9);
                SendMessageW(slider, WM_MOUSEMOVE, MK_LBUTTON,
                             MAKELPARAM(x90, 13));
                pos = (long)SendMessageW(slider, TBM_GETPOS, 0, 0);
                clickOk = clickOk && std::labs(pos - 900) <= 2;
                SendMessageW(slider, WM_LBUTTONUP, 0,
                             MAKELPARAM(x90, 13));
            }
            // Position change invalidates the WHOLE control (ghost).
            // Session 0 has no visible desktop (IsWindowVisible is
            // always false, update regions are discarded), so count
            // the whole-control invalidations in SliderProc instead;
            // the pixel-identical ghost test above covers painting.
            int invalBefore = g_sliderFullInvalidations;
            SendMessageW(slider, TBM_SETPOS, TRUE, 300);
            invalOk = g_sliderFullInvalidations > invalBefore;
            char id2[96];
            snprintf(id2, sizeof id2, "fullInval=%d->%d ",
                     invalBefore, g_sliderFullInvalidations);
            clickDetail += id2;
            g_subclassed.erase(slider);
            DestroyWindow(slider);
        }
        // Video drag-move (manual capture drag, v2.0.27).
        bool dragOk = false, dblDragOk = false, fsDragOk = false;
        {
            HWND video = CreateWindowExW(
                0, L"STATIC", L"",
                WS_CHILD | WS_VISIBLE | SS_BLACKRECT | SS_NOTIFY, 0, 0,
                800, 500, fakeMain, nullptr, GetModuleHandleW(nullptr),
                nullptr);
            g_subclassed[video] = (WNDPROC)SetWindowLongPtrW(
                video, GWLP_WNDPROC, (LONG_PTR)VideoProc);
            RECT before{};
            GetWindowRect(fakeMain, &before);
            SendMessageW(video, WM_LBUTTONDOWN, MK_LBUTTON,
                         MAKELPARAM(100, 100));
            SendMessageW(video, WM_MOUSEMOVE, MK_LBUTTON,
                         MAKELPARAM(160, 140));
            RECT during{};
            GetWindowRect(fakeMain, &during);
            SendMessageW(video, WM_LBUTTONUP, 0, MAKELPARAM(160, 140));
            dragOk = during.left - before.left == 60 &&
                     during.top - before.top == 40;
            // Quick press-after-click must drag, not fullscreen.
            SendMessageW(video, WM_LBUTTONDOWN, MK_LBUTTON,
                         MAKELPARAM(100, 100));
            SendMessageW(video, WM_LBUTTONUP, 0, MAKELPARAM(100, 100));
            SendMessageW(video, WM_LBUTTONDOWN, MK_LBUTTON,
                         MAKELPARAM(100, 100));
            bool pending = g_pendingDblClick;
            SendMessageW(video, WM_MOUSEMOVE, MK_LBUTTON,
                         MAKELPARAM(130, 120));
            RECT after{};
            GetWindowRect(fakeMain, &after);
            SendMessageW(video, WM_LBUTTONUP, 0, MAKELPARAM(130, 120));
            dblDragOk = pending && after.left - during.left == 30 &&
                        after.top - during.top == 20 && !g_fullscreen;
            // Fullscreen: drag does not move.
            g_fullscreen = true;
            SendMessageW(video, WM_LBUTTONDOWN, MK_LBUTTON,
                         MAKELPARAM(100, 100));
            SendMessageW(video, WM_MOUSEMOVE, MK_LBUTTON,
                         MAKELPARAM(200, 200));
            RECT fs{};
            GetWindowRect(fakeMain, &fs);
            SendMessageW(video, WM_LBUTTONUP, 0, MAKELPARAM(200, 200));
            g_fullscreen = false;
            fsDragOk = fs.left == after.left && fs.top == after.top;
            g_subclassed.erase(video);
            DestroyWindow(video);
            SetWindowPos(fakeMain, nullptr, 100, 100, 900, 600,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        // Editor: sync buttons live-apply, align calc, dblclick seek,
        // z-order (front on open, video click raises video).
        bool editorOk = true;
        std::string editorDetail = "skipped(no file)";
        if (!file.empty() && g_mpv.h) {
            std::wstring srt = L"D:\\tmp\\easyplayer_selftest_editor.srt";
            {
                HANDLE f = CreateFileW(srt.c_str(), GENERIC_WRITE, 0,
                                       nullptr, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
                const char* body =
                    "1\n00:00:01,000 --> 00:00:03,000\nfirst line\n\n"
                    "2\n00:00:04,000 --> 00:00:06,000\nsecond line\n\n"
                    "3\n00:00:08,000 --> 00:00:10,000\nthird line\n";
                DWORD w = 0;
                if (f != INVALID_HANDLE_VALUE) {
                    WriteFile(f, body, (DWORD)strlen(body), &w, nullptr);
                    CloseHandle(f);
                }
            }
            LoadFiles({file});
            pump(800);
            g_set.ccOn = true;
            g_set.subDelayMs = 0;
            ApplyMpvSettings();
            g_mpv.Cmd({"sub-add", WideToUtf8(srt), "select"});
            g_externalSubAdded = true;
            pump(400);
            g_mpv.SetProp("pause", "yes");
            SeekTo(2.0);
            pump(400);
            OpenSubtitleEditor(fakeMain);
            pump(300);
            HWND dlg = g_subEditUi ? g_subEditUi->dlg : nullptr;
            bool opened = dlg && IsWindow(dlg) &&
                          GetWindow(dlg, GW_OWNER) == nullptr &&
                          GetDlgItem(dlg, ID_SUBEDIT_SYNC_P500) &&
                          GetDlgItem(dlg, ID_SUBEDIT_SYNC_ALIGN);
            bool frontOnOpen = opened && zAbove(dlg, fakeMain);
            // +0.5 then +1 buttons: immediate mpv sub-delay.
            if (dlg) {
                SendMessageW(dlg, WM_COMMAND, ID_SUBEDIT_SYNC_P500, 0);
                SendMessageW(dlg, WM_COMMAND, ID_SUBEDIT_SYNC_P1000, 0);
            }
            pump(100);
            bool syncOk = g_set.subDelayMs == 1500 &&
                          std::fabs(g_mpv.GetDouble("sub-delay", 0) -
                                    1.5) < 0.01;
            wchar_t valueText[128] = {};
            if (g_subEditUi && g_subEditUi->syncValue)
                GetWindowTextW(g_subEditUi->syncValue, valueText, 128);
            syncOk = syncOk &&
                     std::wstring(valueText).find(L"+1.50") !=
                         std::wstring::npos;
            if (dlg) SendMessageW(dlg, WM_COMMAND, ID_SUBEDIT_SYNC_RESET, 0);
            syncOk = syncOk && g_set.subDelayMs == 0 &&
                     std::fabs(g_mpv.GetDouble("sub-delay", 9)) < 0.01;
            // Align selected cue (start 4.0) to video pos 6.25.
            bool alignOk = false;
            if (g_subEditUi && g_subEditUi->list) {
                SendMessageW(g_subEditUi->list, LB_SETCURSEL, 1, 0);
                SendMessageW(dlg, WM_COMMAND,
                             MAKEWPARAM(ID_SUBEDIT_LIST, LBN_SELCHANGE),
                             (LPARAM)g_subEditUi->list);
                SeekTo(6.25);
                pump(500);
                g_mpv.SetProp("pause", "yes");
                double posBefore = g_mpv.GetDouble("time-pos", 0);
                SendMessageW(dlg, WM_COMMAND, ID_SUBEDIT_SYNC_ALIGN, 0);
                pump(100);
                long long wantMs = SubSyncAlignMs(4000, posBefore);
                wchar_t statusText[512] = {};
                if (g_subEditUi->syncStatus)
                    GetWindowTextW(g_subEditUi->syncStatus, statusText,
                                   512);
                alignOk = std::llabs(g_set.subDelayMs - wantMs) <= 60 &&
                          std::fabs(g_mpv.GetDouble("sub-delay", 0) -
                                    g_set.subDelayMs / 1000.0) < 0.01 &&
                          std::wstring(statusText).find(L"계산") !=
                              std::wstring::npos;
                char ab[160];
                snprintf(ab, sizeof ab,
                         "pos=%.3f wantMs=%lld appliedMs=%d ",
                         posBefore, wantMs, g_set.subDelayMs);
                editorDetail = ab;
            }
            // Double-click cue 0 (start 1.0): seek to 1.0 + delay.
            bool dblOk = false;
            if (g_subEditUi && g_subEditUi->list) {
                double wantPos =
                    CueEffectiveSec(1000, g_set.subDelayMs);
                SendMessageW(g_subEditUi->list, LB_SETCURSEL, 0, 0);
                SendMessageW(dlg, WM_COMMAND,
                             MAKEWPARAM(ID_SUBEDIT_LIST, LBN_DBLCLK),
                             (LPARAM)g_subEditUi->list);
                pump(600);
                double pos = g_mpv.GetDouble("time-pos", 0);
                dblOk = std::fabs(pos - wantPos) < 0.6;
                char db2[128];
                snprintf(db2, sizeof db2, "dblWant=%.3f dblPos=%.3f ",
                         wantPos, pos);
                editorDetail += db2;
            }
            // Clicking the video raises it above the editor.
            {
                HWND video = CreateWindowExW(
                    0, L"STATIC", L"",
                    WS_CHILD | WS_VISIBLE | SS_BLACKRECT | SS_NOTIFY, 0,
                    0, 800, 500, fakeMain, nullptr,
                    GetModuleHandleW(nullptr), nullptr);
                g_subclassed[video] = (WNDPROC)SetWindowLongPtrW(
                    video, GWLP_WNDPROC, (LONG_PTR)VideoProc);
                SendMessageW(video, WM_LBUTTONDOWN, MK_LBUTTON,
                             MAKELPARAM(100, 100));
                SendMessageW(video, WM_LBUTTONUP, 0,
                             MAKELPARAM(100, 100));
                g_subclassed.erase(video);
                DestroyWindow(video);
            }
            pump(200);
            bool videoRaised = !dlg || zAbove(fakeMain, dlg);
            // Reopening brings the editor back in front.
            OpenSubtitleEditor(fakeMain);
            pump(200);
            bool frontAgain = dlg && zAbove(dlg, fakeMain);
            char eb[256];
            snprintf(eb, sizeof eb,
                     "opened=%d front=%d sync=%d align=%d dbl=%d "
                     "raised=%d frontAgain=%d ",
                     opened ? 1 : 0, frontOnOpen ? 1 : 0,
                     syncOk ? 1 : 0, alignOk ? 1 : 0, dblOk ? 1 : 0,
                     videoRaised ? 1 : 0, frontAgain ? 1 : 0);
            editorDetail = eb + editorDetail;
            editorOk = opened && frontOnOpen && syncOk && alignOk &&
                       dblOk && videoRaised && frontAgain;
            if (dlg) SendMessageW(dlg, WM_CLOSE, 0, 0);
            pump(200);
            editorOk = editorOk && !g_subEditUi;
            SetSubDelayMs(0);
            DeleteFileW(srt.c_str());
        }
        g_main = prevMain;
        DestroyWindow(fakeMain);
        g_set = Settings();
        SaveSettings();
        if (g_mpv.h) ApplyMpvSettings();
        char b27[640];
        snprintf(b27, sizeof b27,
                 "unit=%d icon=%d ghost=%d click=%d(%s) inval=%d "
                 "drag=%d dblDrag=%d fsDrag=%d editor=%d(%s) icons[%s]",
                 unitOk ? 1 : 0, iconOk ? 1 : 0, ghostOk ? 1 : 0,
                 clickOk ? 1 : 0, clickDetail.c_str(), invalOk ? 1 : 0,
                 dragOk ? 1 : 0, dblDragOk ? 1 : 0, fsDragOk ? 1 : 0,
                 editorOk ? 1 : 0, editorDetail.c_str(),
                 iconDetail.c_str());
        all &= check("editor/sync/drag/slider/icon sets (v2.0.32)",
                     unitOk && iconOk && ghostOk && clickOk && invalOk &&
                         dragOk && dblDragOk && fsDragOk && editorOk,
                     b27);
    }
    {
        // v2.0.20: URL open units, A-B clip export, mini mode toggle.
        bool urlOk = IsUrlPath(L"https://example.com/a.mp4") &&
                     IsUrlPath(L"rtsp://cam/stream") &&
                     !IsUrlPath(L"D:\\movie.mp4");
        std::wstring clipOut = L"D:\\tmp\\easyplayer_selftest_clip.mp4";
        DeleteFileW(clipOut.c_str());
        bool clipOk = !file.empty() &&
                      ExportClipSync(file, 1.0, 3.0, clipOut) &&
                      FileExists(clipOut);
        long long clipSize = 0;
        {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(clipOut.c_str(), GetFileExInfoStandard,
                                     &fad))
                clipSize = ((long long)fad.nFileSizeHigh << 32) |
                           fad.nFileSizeLow;
        }
        DeleteFileW(clipOut.c_str());
        bool before = g_miniMode;
        ToggleMiniMode();
        bool miniOk = g_miniMode != before;
        ToggleMiniMode();
        miniOk = miniOk && g_miniMode == before;
        char b[256];
        snprintf(b, sizeof b, "url=%d clip=%d(%lld) mini=%d",
                 urlOk ? 1 : 0, clipOk ? 1 : 0, clipSize, miniOk ? 1 : 0);
        all &= check("url open / clip export / mini mode (v2.0.20)",
                     urlOk && clipOk && clipSize > 10000 && miniOk, b);
    }
    {
        int savedMute = g_set.keyMute;
        bool remapOk = TrySetHotkey(0, 'N') && g_set.keyMute == 'N' &&
                       !TrySetHotkey(1, 'N') &&   // duplicate rejected
                       !TrySetHotkey(0, 'Z') &&   // fixed key rejected
                       !TrySetHotkey(0, '1');     // non-letter rejected
        g_set.keyMute = savedMute;
        all &= check("hotkey remap units (v2.0.23)", remapOk, "");
    }
    {
        // v2.0.28: 단축키 설정은 설정창 단축키 탭 안에 (별도 창 없음).
        // Change in the tab is a draft: 확인 applies+persists, 취소
        // discards. Also edited-save naming/overwrite rule.
        INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES};
        InitCommonControlsEx(&icc);
        g_set = Settings();
        SaveSettings();
        HWND dlg = CreateSettingsWindow(nullptr, kSettingsHotkeyTab,
                                        false);
        bool tabOk = dlg && g_setCurrentTab == kSettingsHotkeyTab &&
                     g_setTabList &&
                     SendMessageW(g_setTabList, LB_GETCOUNT, 0, 0) ==
                         kSettingsTabCount &&
                     std::wstring(kSettingsTabs[kSettingsHotkeyTab]) ==
                         L"단축키" &&
                     g_ctl.hotkeyList &&
                     SendMessageW(g_ctl.hotkeyList, LB_GETCOUNT, 0, 0) ==
                         5;
        bool draftOk = false, confirmOk = false, cancelOk = false;
        if (tabOk) {
            SendMessageW(g_ctl.hotkeyList, LB_SETCURSEL, 0, 0);
            SendMessageW(dlg, WM_COMMAND, SID_HOTKEY_CHANGE, 0);
            draftOk = g_hotkeyCapture == 0;
            SendMessageW(dlg, WM_KEYDOWN, 'N', 0);
            wchar_t item[128] = {};
            SendMessageW(g_ctl.hotkeyList, LB_GETTEXT, 0,
                         (LPARAM)item);
            draftOk = draftOk && g_hotkeyCapture == -1 &&
                      g_hotkeyDraft[0] == 'N' &&
                      g_set.keyMute == 'M' &&  // not applied yet
                      std::wstring(item).find(L"N") !=
                          std::wstring::npos;
            SendMessageW(dlg, WM_COMMAND, SID_OK, 0);
            confirmOk = g_set.keyMute == 'N';
            g_set = Settings();
            LoadSettings();
            confirmOk = confirmOk && g_set.keyMute == 'N';
            // Cancel discards: change to P, 취소, still N.
            dlg = CreateSettingsWindow(nullptr, kSettingsHotkeyTab,
                                       false);
            SendMessageW(g_ctl.hotkeyList, LB_SETCURSEL, 0, 0);
            SendMessageW(dlg, WM_COMMAND, SID_HOTKEY_CHANGE, 0);
            SendMessageW(dlg, WM_KEYDOWN, 'P', 0);
            bool draftP = g_hotkeyDraft[0] == 'P' &&
                          g_set.keyMute == 'N';
            SendMessageW(dlg, WM_COMMAND, SID_CANCEL, 0);
            cancelOk = draftP && g_set.keyMute == 'N';
            g_set = Settings();
            LoadSettings();
            cancelOk = cancelOk && g_set.keyMute == 'N';
        }
        char hb[192];
        snprintf(hb, sizeof hb, "tab=%d draft=%d confirm=%d cancel=%d",
                 tabOk ? 1 : 0, draftOk ? 1 : 0, confirmOk ? 1 : 0,
                 cancelOk ? 1 : 0);
        all &= check("hotkey settings tab draft/confirm/cancel (v2.0.28)",
                     tabOk && draftOk && confirmOk && cancelOk, hb);
        g_set = Settings();
        SaveSettings();
        // Edited save: source movie.en.srt still saves as movie.smi
        // (media name, no suffix); existing movie.smi is not
        // silently overwritten (selftest resolve = would ask).
        std::wstring dir = L"D:\\tmp\\easyplayer_selftest_savename";
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        std::vector<SubCue> cues = {
            {"00:00:01,000 --> 00:00:02,000", "Hello"}};
        std::wstring saved;
        DeleteFileW((dir + L"\\movie.smi").c_str());
        bool saveOk = DoSaveEditedSubtitle(
                          nullptr, cues, dir + L"\\movie.en.srt",
                          dir + L"\\movie.mkv", "en", "smi", 0, saved) &&
                      saved == dir + L"\\movie.smi" &&
                      FileExists(saved);
        std::string before = ReadWholeFileUtf8(saved);
        std::wstring saved2;
        bool askOk = !DoSaveEditedSubtitle(
                         nullptr, cues, dir + L"\\movie.en.srt",
                         dir + L"\\movie.mkv", "en", "smi", 0, saved2) &&
                     ReadWholeFileUtf8(dir + L"\\movie.smi") == before;
        DeleteFileW((dir + L"\\movie.smi").c_str());
        RemoveDirectoryW(dir.c_str());
        all &= check("edited save name movie.smi + overwrite ask (v2.0.28)",
                     saveOk && askOk, WideToUtf8(saved));
    }
    {
        // v2.0.32: 오디오 출력장치 선택 + maximize/restore video fit.
        g_set = Settings();
        SaveSettings();
        // --- device enumeration (real system devices via mpv) ---
        std::vector<AudioDevice> devs = ListAudioDevices();
        bool enumOk = !devs.empty() && devs[0].name == "auto" &&
                      !devs[0].label.empty() &&
                      devs[0].label != L"기본";
        std::string devDetail;
        int wasapiCount = 0, defaultCount = 0;
        std::string firstWasapi;
        for (auto& d : devs) {
            devDetail += d.name + "=" + WideToUtf8(d.label) + " | ";
            if (d.name.rfind("wasapi/", 0) == 0) {
                wasapiCount++;
                if (firstWasapi.empty()) firstWasapi = d.name;
                enumOk = enumOk && !d.desc.empty();
            }
            if (d.isDefault) defaultCount++;
        }
        // --- select a real device: mpv property + save/restore ---
        bool selectOk = true, menuOk = true, settingsOk = true;
        if (!firstWasapi.empty() && g_mpv.h) {
            int idx = -1;
            for (size_t i = 0; i < devs.size(); i++)
                if (devs[i].name == firstWasapi) idx = (int)i;
            SelectAudioDevice(devs[idx]);
            selectOk = g_set.audioDevice == firstWasapi &&
                       g_mpv.GetString("audio-device") == firstWasapi &&
                       !g_audioDeviceMissing;
            g_set = Settings();
            LoadSettings();
            selectOk = selectOk && g_set.audioDevice == firstWasapi &&
                       !g_set.audioDeviceLabel.empty();
            ApplyAudioDevice();
            // Menu: device submenu lists it checked.
            HMENU sm = BuildSoundMenu();
            bool foundChecked = false;
            std::function<void(HMENU)> walkM = [&](HMENU m) {
                int n = GetMenuItemCount(m);
                for (int i = 0; i < n; i++) {
                    if ((int)GetMenuItemID(m, i) ==
                            ID_AUDIO_DEVICE_BASE + idx &&
                        (GetMenuState(m, i, MF_BYPOSITION) & MF_CHECKED))
                        foundChecked = true;
                    HMENU sub = GetSubMenu(m, i);
                    if (sub) walkM(sub);
                }
            };
            walkM(sm);
            DestroyMenu(sm);
            menuOk = foundChecked;
            // Settings 소리 tab: combo shows it, 확인 to auto applies.
            HWND dlg = CreateSettingsWindow(nullptr, 3, false);
            settingsOk = dlg && g_ctl.audioDevice &&
                         SendMessageW(g_ctl.audioDevice, CB_GETCOUNT,
                                      0, 0) ==
                             (LRESULT)ListAudioDevicesForUi().size() &&
                         SendMessageW(g_ctl.audioDevice, CB_GETCURSEL,
                                      0, 0) == idx;
            if (dlg) {
                SendMessageW(g_ctl.audioDevice, CB_SETCURSEL, 0, 0);
                SendMessageW(dlg, WM_COMMAND, SID_OK, 0);
                settingsOk = settingsOk &&
                             g_set.audioDevice == "auto" &&
                             g_mpv.GetString("audio-device") == "auto";
            }
        }
        // --- missing device: fallback to default + shown ---
        g_set.audioDevice =
            "wasapi/{00000000-0000-0000-0000-000000000000}";
        g_set.audioDeviceLabel = L"없는 테스트 장치";
        SaveSettings();
        bool fallbackOk = !ApplyAudioDevice() && g_audioDeviceMissing &&
                          (!g_mpv.h ||
                           g_mpv.GetString("audio-device") == "auto");
        {
            std::vector<AudioDevice> ui = ListAudioDevicesForUi();
            fallbackOk = fallbackOk && !ui.empty() && ui.back().missing &&
                         ui.back().label.find(L"연결 안 됨") !=
                             std::wstring::npos &&
                         ui.back().label.find(L"없는 테스트 장치") !=
                             std::wstring::npos;
        }
        g_set = Settings();
        SaveSettings();
        ApplyAudioDevice();
        fallbackOk = fallbackOk && !g_audioDeviceMissing;
        char ab2[1024];
        snprintf(ab2, sizeof ab2,
                 "devs=%zu wasapi=%d default=%d select=%d menu=%d "
                 "settings=%d fallback=%d [%s]",
                 devs.size(), wasapiCount, defaultCount,
                 selectOk ? 1 : 0, menuOk ? 1 : 0,
                 settingsOk ? 1 : 0, fallbackOk ? 1 : 0,
                 devDetail.c_str());
        all &= check("audio output device list/select/save/fallback "
                     "(v2.0.32)",
                     enumOk && selectOk && menuOk && settingsOk &&
                         fallbackOk,
                     ab2);

        // --- maximize/restore/resize/fullscreen video fit ---
        // Real MainProc window + a fake mpv render child inside
        // g_video. Sizes are read immediately after each size
        // change returns (no message pump): the video area and
        // the render child must already match the client area
        // exactly, with no intermediate smaller size.
        INITCOMMONCONTROLSEX icc2{sizeof(icc2), ICC_BAR_CLASSES};
        InitCommonControlsEx(&icc2);
        static bool mainReg = false;
        if (!mainReg) {
            mainReg = true;
            WNDCLASSW wc{};
            wc.style = CS_DBLCLKS;
            wc.lpfnWndProc = MainProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"EasyPlayerMain";
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
            RegisterClassW(&wc);
        }
        HWND prevMain2 = g_main, prevVideo = g_video;
        HWND prevBarBg = g_barBg;
        HWND prevBtns[] = {g_btnPlay, g_btnSpeed, g_btnCc, g_btnMute,
                           g_btnUpdate, g_btnCaption, g_seek, g_vol,
                           g_status, g_time, g_musicLabel, g_tooltip};
        int prevDpi = g_dpi;
        bool prevFs = g_fullscreen, prevBar = g_barVisible;
        bool prevMini = g_miniMode, prevMiniBar = g_miniBarShown;
        g_miniMode = false;
        g_miniBarShown = false;
        g_barVisible = true;
        g_fullscreen = false;
        HWND main2 = CreateWindowExW(
            0, L"EasyPlayerMain", L"EasyPlayer",
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, 50, 50, 1100, 720,
            nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        bool resizeOk = main2 != nullptr && g_video != nullptr;
        std::string resizeDetail;
        HWND fakeMpv = nullptr;
        if (resizeOk) {
            fakeMpv = CreateWindowExW(
                0, L"STATIC", L"",
                WS_CHILD | WS_VISIBLE | SS_BLACKRECT, 0, 0, 100, 100,
                g_video, nullptr, GetModuleHandleW(nullptr), nullptr);
            auto measure = [&](const char* what, bool fs) {
                RECT client{}, vr{}, cr{};
                GetClientRect(main2, &client);
                GetWindowRect(g_video, &vr);
                GetWindowRect(fakeMpv, &cr);
                int wantH = fs ? (int)client.bottom
                               : (int)client.bottom - BarH();
                bool ok = vr.right - vr.left == client.right &&
                          vr.bottom - vr.top == wantH &&
                          cr.left == vr.left && cr.top == vr.top &&
                          cr.right == vr.right &&
                          cr.bottom == vr.bottom;
                char mb2[192];
                snprintf(mb2, sizeof mb2,
                         "%s client=%ldx%ld video=%ldx%ld "
                         "child=%ldx%ld ok=%d; ",
                         what, client.right, client.bottom,
                         vr.right - vr.left, vr.bottom - vr.top,
                         cr.right - cr.left, cr.bottom - cr.top,
                         ok ? 1 : 0);
                resizeDetail += mb2;
                return ok;
            };
            ShowWindow(main2, SW_SHOWNOACTIVATE);
            Layout();
            resizeOk = measure("show", false) && resizeOk;
            ShowWindow(main2, SW_MAXIMIZE);
            resizeOk = measure("maximize", false) && resizeOk;
            ShowWindow(main2, SW_RESTORE);
            resizeOk = measure("restore", false) && resizeOk;
            SetWindowPos(main2, nullptr, 50, 50, 1280, 800,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            resizeOk = measure("drag1280", false) && resizeOk;
            SetWindowPos(main2, nullptr, 50, 50, 900, 600,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            resizeOk = measure("drag900", false) && resizeOk;
            SetFullscreen(true);
            resizeOk = measure("fullscreen", true) && resizeOk;
            SetFullscreen(false);
            resizeOk = measure("fs-restore", false) && resizeOk;
            // Opaque bar background + position-based auto-hide
            // activity (v2.0.36): barBg is a visible bottom strip
            // in windowed and fullscreen, hides with the bar, and
            // only real cursor movement counts as activity.
            // (WS_VISIBLE style, not IsWindowVisible: main2's
            // ancestor chain is not visible in session 0.)
            {
                RECT client{}, br{};
                GetClientRect(main2, &client);
                if (g_barBg) GetWindowRect(g_barBg, &br);
                int barStage = 0;
                bool barBgOk = g_barBg && (GetWindowLongPtrW(g_barBg, GWL_STYLE) & WS_VISIBLE) &&
                               br.right - br.left == client.right &&
                               br.bottom - br.top == BarH();
                if (barBgOk) barStage |= 1;
                SetFullscreen(true);
                GetClientRect(main2, &client);
                if (g_barBg) GetWindowRect(g_barBg, &br);
                if (g_barBg && (GetWindowLongPtrW(g_barBg, GWL_STYLE) & WS_VISIBLE) &&
                    br.right - br.left == client.right &&
                    br.bottom - br.top == BarH())
                    barStage |= 2;
                barBgOk = barBgOk && (barStage & 2);
                g_barVisible = false;
                Layout();
                if (g_barBg && !(GetWindowLongPtrW(g_barBg, GWL_STYLE) & WS_VISIBLE)) barStage |= 4;
                barBgOk = barBgOk && (barStage & 4);
                g_barVisible = true;
                Layout();
                if (g_barBg && (GetWindowLongPtrW(g_barBg, GWL_STYLE) & WS_VISIBLE)) barStage |= 8;
                barBgOk = barBgOk && (barStage & 8);
                SetFullscreen(false);
                bool cursorOk =
                    !CursorMovedEnough(POINT{100, 100}, POINT{100, 100}) &&
                    !CursorMovedEnough(POINT{100, 100}, POINT{102, 101}) &&
                    CursorMovedEnough(POINT{100, 100}, POINT{103, 100}) &&
                    CursorMovedEnough(POINT{100, 100}, POINT{100, 90});
                char bb[256];
                snprintf(bb, sizeof bb,
                         "barBg=%d stage=%d cursor=%d bg=%p vis=%d rect=%ldx%ld "
                         "client=%ldx%ld barH=%d mainVis=%d bgStyle=%llx barVis=%d mini=%d; ",
                         barBgOk ? 1 : 0, barStage, cursorOk ? 1 : 0,
                         (void*)g_barBg,
                         g_barBg && (GetWindowLongPtrW(g_barBg, GWL_STYLE) & WS_VISIBLE) ? 1 : 0,
                         br.right - br.left, br.bottom - br.top,
                         client.right, client.bottom, BarH(),
                         IsWindowVisible(main2) ? 1 : 0,
                         (unsigned long long)(g_barBg ? GetWindowLongPtrW(g_barBg, GWL_STYLE) : 0),
                         g_barVisible ? 1 : 0, g_miniMode ? 1 : 0);
                resizeDetail += bb;
                resizeOk = resizeOk && barBgOk && cursorOk;
            }
            // No-flicker (v2.0.37, user: right-click/적용 made
            // the bar buttons flicker like they were being
            // recreated): a Layout with nothing changed must
            // move/raise nothing, and re-applying the current
            // theme/icon set must redraw nothing.
            {
                int moves0 = g_layoutMoves, raises0 = g_layoutRaises;
                Layout();
                Layout();
                bool layoutNoop = g_layoutMoves == moves0 &&
                                  g_layoutRaises == raises0;
                int theme0 = g_themeApplies, icon0 = g_iconApplies;
                ApplyTheme(g_themeIndex);
                ApplyIconSet(g_iconSetIndex);
                bool applyNoop = g_themeApplies == theme0 &&
                                 g_iconApplies == icon0;
                char fb[160];
                snprintf(fb, sizeof fb,
                         "layoutNoop=%d(moves+%d raises+%d) "
                         "themeIconNoop=%d; ",
                         layoutNoop ? 1 : 0, g_layoutMoves - moves0,
                         g_layoutRaises - raises0,
                         applyNoop ? 1 : 0);
                resizeDetail += fb;
                resizeOk = resizeOk && layoutNoop && applyNoop;
            }
            resizeOk = resizeOk && g_dwmTransitionsDisabled;
            // v2.0.33 restore overlay: letterbox math matches
            // mpv's own rounding (measured screenshot bboxes),
            // a prepared frame shows at the exact final video
            // rect, Layout does not resize/subclass it, and it
            // hides cleanly. (Real screenshot grab needs a VO;
            // selftest mpv is vo=null, so Prepare must fail soft.)
            {
                RECT a = VideoRectInArea(884, 467, 1280, 720, false);
                RECT b = VideoRectInArea(1024, 651, 1280, 720, false);
                RECT c = VideoRectInArea(600, 800, 1280, 720, false);
                RECT d = VideoRectInArea(884, 467, 1280, 720, true);
                bool mathOk =
                    a.left == 27 && a.top == 0 && a.right == 857 &&
                    a.bottom == 467 && b.left == 0 && b.top == 37 &&
                    b.right == 1024 && b.bottom == 613 &&
                    c.left == 0 && c.top == 231 && c.right == 600 &&
                    c.bottom == 569 && d.left == 0 && d.top == 0 &&
                    d.right == 884 && d.bottom == 467;
                bool prepSoftFail = !PrepareRestoreOverlay(884, 467);
                if (!prepSoftFail) HideRestoreOverlay();
                // Fake prepared frame at the restored size.
                RECT client{};
                GetClientRect(main2, &client);
                int areaW = client.right;
                int areaH = client.bottom - BarH();
                RECT vr = VideoRectInArea(areaW, areaH, 1280, 720,
                                          false);
                HDC dc = GetDC(nullptr);
                HDC mem = CreateCompatibleDC(dc);
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = areaW;
                bi.bmiHeader.biHeight = -areaH;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                void* bits = nullptr;
                g_overlayBmp = CreateDIBSection(
                    mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                DeleteDC(mem);
                ReleaseDC(nullptr, dc);
                g_overlayBmpW = areaW;
                g_overlayBmpH = areaH;
                g_overlayAreaW = areaW;
                g_overlayAreaH = areaH;
                g_overlayVideoRect = vr;
                g_overlayPending = g_overlayBmp != nullptr;
                bool shown = ActivateRestoreOverlay(areaW, areaH);
                RECT orc{};
                if (g_restoreOverlay)
                    GetWindowRect(g_restoreOverlay, &orc);
                RECT vrc{};
                GetWindowRect(g_video, &vrc);
                // v2.0.34: overlay is a MAIN-window child covering
                // the whole video area (a g_video child never
                // covers mpv's swapchain plane -- measured).
                bool rectOk =
                    shown && g_restoreOverlay &&
                    GetParent(g_restoreOverlay) == main2 &&
                    (GetWindowLongPtrW(g_restoreOverlay, GWL_STYLE) &
                     WS_VISIBLE) &&
                    orc.left - vrc.left == 0 &&
                    orc.top - vrc.top == 0 &&
                    orc.right - orc.left == areaW &&
                    orc.bottom - orc.top == areaH;
                Layout();  // must not resize the overlay to area
                RECT orc2{};
                if (g_restoreOverlay)
                    GetWindowRect(g_restoreOverlay, &orc2);
                bool layoutOk = orc2.left == orc.left &&
                                orc2.top == orc.top &&
                                orc2.right == orc.right &&
                                orc2.bottom == orc2.bottom &&
                                orc2.bottom == orc.bottom;
                SubclassVideoChildren();
                bool subclassOk =
                    !g_subclassed.count(g_restoreOverlay);
                HideRestoreOverlay();
                bool hideOk = g_restoreOverlay &&
                              !(GetWindowLongPtrW(g_restoreOverlay,
                                                  GWL_STYLE) &
                                WS_VISIBLE) &&
                              !g_overlayActive && !g_overlayBmp;
                char ob[256];
                snprintf(ob, sizeof ob,
                         "math=%d prepSoftFail=%d shown=%d rect=%d "
                         "layout=%d subclass=%d hide=%d area=%dx%d "
                         "vr=%ld,%ld-%ld,%ld",
                         mathOk ? 1 : 0, prepSoftFail ? 1 : 0,
                         shown ? 1 : 0, rectOk ? 1 : 0,
                         layoutOk ? 1 : 0, subclassOk ? 1 : 0,
                         hideOk ? 1 : 0, areaW, areaH, vr.left, vr.top,
                         vr.right, vr.bottom);
                all &= check("restore overlay main-child full-area frame "
                             "(v2.0.33)",
                             mathOk && rectOk &&
                                 layoutOk && subclassOk && hideOk,
                             ob);
                DestroyRestoreOverlay();
                g_overlayStop = false;  // selftest only; app exits
            }
            // v2.0.33 integration: SC_MAXIMIZE -> SC_RESTORE on
            // the real MainProc window must show the overlay at
            // the final video rect right after restore returns,
            // then hide it by itself (mpv osd match or timeout).
            {
                SendMessageW(main2, WM_SYSCOMMAND, SC_MAXIMIZE, 0);
                bool maxOk = IsZoomed(main2) != 0;
                SendMessageW(main2, WM_SYSCOMMAND, SC_RESTORE, 0);
                bool restoredOk = !IsZoomed(main2);
                RECT client{}, vrc{}, orc{};
                GetClientRect(main2, &client);
                GetWindowRect(g_video, &vrc);
                bool overlayShown =
                    g_restoreOverlay && g_overlayActive &&
                    (GetWindowLongPtrW(g_restoreOverlay, GWL_STYLE) &
                     WS_VISIBLE);
                if (g_restoreOverlay)
                    GetWindowRect(g_restoreOverlay, &orc);
                int areaW = client.right;
                int areaH = client.bottom - BarH();
                bool rectOk =
                    overlayShown && g_overlayAreaW == areaW &&
                    g_overlayAreaH == areaH &&
                    GetParent(g_restoreOverlay) == main2 &&
                    orc.left - vrc.left == 0 &&
                    orc.top - vrc.top == 0 &&
                    orc.right - orc.left == areaW &&
                    orc.bottom - orc.top == areaH &&
                    g_overlayBmpW == orc.right - orc.left &&
                    g_overlayBmpH == orc.bottom - orc.top;
                // Pump until the watcher hides it (<=2s).
                long long deadline = NowMs() + 2000;
                MSG msg;
                while (g_overlayActive && NowMs() < deadline) {
                    while (PeekMessageW(&msg, nullptr, 0, 0,
                                        PM_REMOVE)) {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                    Sleep(5);
                }
                bool autoHideOk =
                    !g_overlayActive && g_restoreOverlay &&
                    !(GetWindowLongPtrW(g_restoreOverlay, GWL_STYLE) &
                      WS_VISIBLE);
                char ib[256];
                snprintf(ib, sizeof ib,
                         "max=%d restored=%d shown=%d rect=%d "
                         "autoHide=%d area=%dx%d overlay=%ldx%ld@%ld,%ld",
                         maxOk ? 1 : 0, restoredOk ? 1 : 0,
                         overlayShown ? 1 : 0, rectOk ? 1 : 0,
                         autoHideOk ? 1 : 0, areaW, areaH,
                         orc.right - orc.left, orc.bottom - orc.top,
                         orc.left - vrc.left, orc.top - vrc.top);
                all &= check("restore overlay SC_RESTORE integration "
                             "(v2.0.33)",
                             maxOk && restoredOk && rectOk &&
                                 autoHideOk,
                             ib);
                DestroyRestoreOverlay();
                g_overlayStop = false;  // selftest only; app exits
            }
            // v2.0.35 integration: Enter fullscreen enter/exit
            // must show the overlay at the target area with mpv
            // hidden (fake prepared frame; selftest mpv is
            // vo=null so a real grab fails soft and the pending
            // frame is used), then hide by itself.
            {
                auto fakeFrame = []() {
                    HDC dc = GetDC(nullptr);
                    HDC mem = CreateCompatibleDC(dc);
                    BITMAPINFO bi{};
                    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bi.bmiHeader.biWidth = 100;
                    bi.bmiHeader.biHeight = -100;
                    bi.bmiHeader.biPlanes = 1;
                    bi.bmiHeader.biBitCount = 32;
                    bi.bmiHeader.biCompression = BI_RGB;
                    void* bits = nullptr;
                    if (g_overlayBmp) DeleteObject(g_overlayBmp);
                    g_overlayBmp = CreateDIBSection(
                        mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                    DeleteDC(mem);
                    ReleaseDC(nullptr, dc);
                    g_overlayBmpW = 100;
                    g_overlayBmpH = 100;
                    g_overlayPending = g_overlayBmp != nullptr;
                };
                fakeFrame();
                SetFullscreen(true);
                RECT client{}, orc{};
                GetClientRect(main2, &client);
                if (g_restoreOverlay)
                    GetWindowRect(g_restoreOverlay, &orc);
                bool fsInOk =
                    g_fullscreen && g_overlayActive &&
                    g_restoreOverlay &&
                    (GetWindowLongPtrW(g_restoreOverlay, GWL_STYLE) &
                     WS_VISIBLE) &&
                    GetParent(g_restoreOverlay) == nullptr &&
                    g_overlayAreaW.load() == client.right &&
                    g_overlayAreaH.load() == client.bottom &&
                    orc.right - orc.left == client.right &&
                    orc.bottom - orc.top == client.bottom &&
                    !(GetWindowLongPtrW(fakeMpv, GWL_STYLE) &
                      WS_VISIBLE);
                // Exit re-grabs (fails soft, vo=null) and keeps
                // the active cover retargeted to the restored
                // area; seed a pending frame only if it dropped.
                SetFullscreen(false);
                GetClientRect(main2, &client);
                if (g_restoreOverlay)
                    GetWindowRect(g_restoreOverlay, &orc);
                int exitAreaH = client.bottom - BarH();
                bool fsOutOk =
                    !g_fullscreen && g_overlayActive &&
                    g_restoreOverlay &&
                    (GetWindowLongPtrW(g_restoreOverlay, GWL_STYLE) &
                     WS_VISIBLE) &&
                    g_overlayAreaW.load() == client.right &&
                    g_overlayAreaH.load() == exitAreaH &&
                    orc.right - orc.left == client.right &&
                    orc.bottom - orc.top == exitAreaH &&
                    !(GetWindowLongPtrW(fakeMpv, GWL_STYLE) &
                      WS_VISIBLE);
                long long deadline = NowMs() + 3000;
                MSG msg;
                while (g_overlayActive && NowMs() < deadline) {
                    while (PeekMessageW(&msg, nullptr, 0, 0,
                                        PM_REMOVE)) {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                    Sleep(5);
                }
                bool fsHideOk =
                    !g_overlayActive &&
                    (GetWindowLongPtrW(fakeMpv, GWL_STYLE) &
                     WS_VISIBLE);
                char fb[256];
                snprintf(fb, sizeof fb,
                         "fsIn=%d fsOut=%d autoHide=%d client=%ldx%ld "
                         "area=%dx%d",
                         fsInOk ? 1 : 0, fsOutOk ? 1 : 0,
                         fsHideOk ? 1 : 0, client.right,
                         client.bottom, g_overlayAreaW.load(),
                         g_overlayAreaH.load());
                all &= check("fullscreen overlay enter/exit "
                             "(v2.0.35)",
                             fsInOk && fsOutOk && fsHideOk, fb);
                DestroyRestoreOverlay();
                g_overlayStop = false;  // selftest only; app exits
            }
            // Destroy without MainProc WM_DESTROY (it would shut
            // down the selftest mpv / delete the instance file).
            SetWindowLongPtrW(main2, GWLP_WNDPROC,
                              (LONG_PTR)DefWindowProcW);
            DestroyWindow(main2);
        }
        g_main = prevMain2;
        g_video = prevVideo;
        g_barBg = prevBarBg;
        g_btnPlay = prevBtns[0]; g_btnSpeed = prevBtns[1];
        g_btnCc = prevBtns[2]; g_btnMute = prevBtns[3];
        g_btnUpdate = prevBtns[4]; g_btnCaption = prevBtns[5];
        g_seek = prevBtns[6]; g_vol = prevBtns[7];
        g_status = prevBtns[8]; g_time = prevBtns[9];
        g_musicLabel = prevBtns[10]; g_tooltip = prevBtns[11];
        g_dpi = prevDpi;
        g_fullscreen = prevFs;
        g_barVisible = prevBar;
        g_miniMode = prevMini;
        g_miniBarShown = prevMiniBar;
        g_set = Settings();
        SaveSettings();
        if (g_mpv.h) ApplyMpvSettings();
        all &= check("maximize/restore/resize/fullscreen video fit "
                     "immediately (v2.0.32)",
                     resizeOk, resizeDetail);
    }
    // update check against a fake local manifest
    {
        wchar_t url[256];
        swprintf(url, 256, L"http://127.0.0.1:%d/fake-versions.json?v=9.9.9", g_port);
        AiOpenUpdater::ProgramUpdateInfo info;
        auto st = CheckUpdateSync(url, kAppVersion, info);
        all &= check("update check detects newer (fake manifest)",
                     st == AiOpenUpdater::CheckStatus::UpdateAvailable &&
                     info.version == L"9.9.9",
                     WideToUtf8(info.version));
        swprintf(url, 256, L"http://127.0.0.1:%d/fake-versions.json?v=%s", g_port, kAppVersion);
        st = CheckUpdateSync(url, kAppVersion, info);
        all &= check("update check up-to-date (fake manifest)",
                     st == AiOpenUpdater::CheckStatus::UpToDate);
        // hash mismatch must refuse (fake setup bytes, zero hash)
        swprintf(url, 256, L"http://127.0.0.1:%d/fake-versions.json?v=9.9.9", g_port);
        CheckUpdateSync(url, kAppVersion, info);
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
    DeleteFileW(g_settingsPathOverride.c_str());
    g_settingsPathOverride.clear();
    return all ? 0 : 1;
}

// Headless subtitle translation (verification / scripting):
//   EasyPlayer.exe --translate-subtitle <input> <output.smi> [source] [target]
// (output extension picks SMI/SRT)
// Input is a subtitle file (.srt/.vtt/.ass/.ssa/.smi) or a media file
// (first embedded text subtitle track). Source defaults to the saved
// setting ("auto" = LanguageDetector), target to the saved translate
// language. Uses the same ghost Chrome profile and job as the GUI; if
// it had to launch Chrome itself it closes it again so the profile is
// not left locked. Exit: 0 translated, 4 already target language,
// 1 error. Progress/messages go to the parent console.
static void ConsoleLine(const std::wstring& line) {
    // Redirected stdout (file/pipe): write UTF-8 there so CLI runs
    // can be logged; WriteConsoleW would bypass the redirection.
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE &&
        GetFileType(out) != FILE_TYPE_CHAR) {
        std::string utf8 = WideToUtf8(line) + "\r\n";
        DWORD w = 0;
        WriteFile(out, utf8.data(), (DWORD)utf8.size(), &w, nullptr);
        return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        DWORD w = 0;
        std::wstring text = line + L"\r\n";
        WriteConsoleW(GetStdHandle(STD_OUTPUT_HANDLE), text.c_str(),
                      (DWORD)text.size(), &w, nullptr);
    }
}
static int RunTranslateSubtitleCli(const std::wstring& input,
                                   const std::wstring& output,
                                   const std::string& sourceArg,
                                   const std::string& targetArg) {
    if (!StartServer()) {
        ConsoleLine(L"로컬 서버 시작 실패");
        return 1;
    }
    SubTranslateJob job;
    job.outputPath = output;
    job.mediaPath = input;
    job.sourceSetting = sourceArg.empty() ? g_set.subTranslateSource
                                          : sourceArg;
    job.target = targetArg.empty() ? g_set.translateLang : targetArg;
    std::wstring ext = FileExtLower(input);
    bool isSubFile = ext == L".srt" || ext == L".vtt" || ext == L".ass" ||
                     ext == L".ssa" || ext == L".smi";
    if (isSubFile) {
        if (ext == L".srt") {
            job.cues = ParseSrt(ReadWholeFileUtf8(input));
        } else {
            std::wstring tmp = TempSrtPath();
            if (!ConvertSubToSrt(input, -1, tmp)) {
                ConsoleLine(L"자막 파일 변환 실패: " + input);
                return 1;
            }
            job.cues = ParseSrt(ReadWholeFileUtf8(tmp));
            DeleteFileW(tmp.c_str());
        }
    } else {
        // Media file: list streams with ffmpeg, take the first text
        // subtitle stream (image subtitles cannot be translated).
        std::string listing;
        RunFfmpeg(L"-i " + QuoteArg(input), 60000, &listing);
        int chosen = -1;
        std::string chosenCodec, chosenLang;
        bool sawImage = false;
        size_t pos = 0;
        while (pos < listing.size()) {
            size_t eol = listing.find('\n', pos);
            std::string line = listing.substr(
                pos, eol == std::string::npos ? std::string::npos : eol - pos);
            pos = eol == std::string::npos ? listing.size() : eol + 1;
            size_t sp = line.find("Stream #0:");
            if (sp == std::string::npos) continue;
            size_t subPos = line.find(": Subtitle: ");
            if (subPos == std::string::npos) continue;
            int idx = atoi(line.c_str() + sp + 10);
            std::string codec = line.substr(subPos + 12);
            size_t cEnd = codec.find_first_of(" (");
            if (cEnd != std::string::npos) codec = codec.substr(0, cEnd);
            std::string lang;
            size_t lp = line.find('(', sp);
            if (lp != std::string::npos && lp < subPos) {
                size_t rp = line.find(')', lp);
                if (rp != std::string::npos && rp < subPos)
                    lang = line.substr(lp + 1, rp - lp - 1);
            }
            if (IsImageSubCodec(codec)) { sawImage = true; continue; }
            if (chosen < 0) {
                chosen = idx;
                chosenCodec = codec;
                chosenLang = lang;
            }
        }
        if (chosen < 0) {
            ConsoleLine(sawImage
                            ? L"이미지 자막만 있어 번역할 수 없습니다."
                            : L"내장 텍스트 자막 트랙을 찾지 못했습니다.");
            return 1;
        }
        job.trackLangHint = TrackLangToSource(chosenLang);
        std::wstring tmp = TempSrtPath();
        if (!ConvertSubToSrt(input, chosen, tmp)) {
            ConsoleLine(L"내장 자막 추출 실패 (코덱: " +
                        Utf8ToWide(chosenCodec) + L")");
            return 1;
        }
        job.cues = ParseSrt(ReadWholeFileUtf8(tmp));
        DeleteFileW(tmp.c_str());
    }
    if (job.cues.empty()) {
        ConsoleLine(L"번역할 자막 줄이 없습니다: " + input);
        return 1;
    }
    ConsoleLine(L"자막 " + std::to_wstring(job.cues.size()) +
                L"줄 번역 시작 (" + Utf8ToWide(job.sourceSetting) +
                L" → " + Utf8ToWide(job.target) + L")");
    std::wstring lastText;
    job.progress = [&](int, const std::wstring& text) {
        if (text != lastText) {
            lastText = text;
            ConsoleLine(text);
        }
    };
    RunSubTranslateJob(job);
    if (!job.detectedSource.empty())
        ConsoleLine(L"감지된 원본 언어: " + Utf8ToWide(job.detectedSource));
    ConsoleLine(job.message);
    g_running = false;
    if (job.state == 1) return 0;
    if (job.state == 4) return 4;
    return 1;
}

// Headless whisper subtitle generation (verification / scripting):
//   EasyPlayer.exe --whisper-subtitle <media> [output.smi] [lang] [model] [auto|gpu|cpu]
// Lang defaults to the saved setting ("auto" = detect), model to the
// saved model; the model is downloaded on first use exactly like the
// GUI path. Output defaults to the naming rule in the saved subtitle
// format (SMI unless changed; <파일이름>.smi, no suffix). With no
// explicit output, an existing default name is an error (never
// silently overwritten, never renamed with a suffix): pass an
// explicit output name to choose. An explicit output name's
// extension picks the format. Exit: 0 done, 2 cancelled,
// 1 error. Progress/messages go to the parent console.
static double ProbeDurationSec(const std::wstring& mediaPath) {
    std::string listing;
    RunFfmpeg(L"-i " + QuoteArg(mediaPath), 60000, &listing);
    size_t p = listing.find("Duration: ");
    if (p == std::string::npos) return 0;
    int h = 0, m = 0;
    double sec = 0;
    if (sscanf_s(listing.c_str() + p + 10, "%d:%d:%lf", &h, &m, &sec) != 3)
        return 0;
    return h * 3600 + m * 60 + sec;
}
static int RunWhisperSubtitleCli(const std::wstring& mediaPath,
                                 const std::wstring& output,
                                 const std::string& langArg,
                                 const std::string& modelArg,
                                 const std::string& deviceArg = "") {
    WhisperJob job;
    job.mediaPath = mediaPath;
    job.outputOverride = output;
    job.langSetting = langArg.empty() ? g_set.whisperLang : langArg;
    job.modelId = modelArg.empty() ? g_set.whisperModel : modelArg;
    job.deviceSetting = deviceArg.empty() ? g_set.whisperDevice : deviceArg;
    job.subFormat = g_set.subFileFormat;
    if (output.empty()) {
        std::wstring def = WhisperOutputPath(mediaPath, job.subFormat);
        if (FileExists(def)) {
            ConsoleLine(L"이미 있는 파일이라 덮어쓰지 않습니다: " + def +
                        L" (다른 이름을 출력 인자로 지정하세요)");
            return 1;
        }
    }
    job.durationSec = ProbeDurationSec(mediaPath);
    ConsoleLine(L"음성인식 자막 생성 시작: " + mediaPath + L" (모델 " +
                Utf8ToWide(job.modelId) + L", 언어 " +
                Utf8ToWide(job.langSetting) + L", 길이 " +
                Utf8ToWide(FmtTime(job.durationSec)) + L")");
    std::wstring lastText;
    job.progress = [&](int pct, const std::wstring& text) {
        std::wstring line =
            L"[" + std::to_wstring(pct) + L"%] " + text;
        if (line != lastText) {
            lastText = line;
            ConsoleLine(line);
        }
    };
    job.log = [](const std::wstring& line) {
        ConsoleLine(L"[로그] " + line);
    };
    RunWhisperJob(job);
    if (job.state == 1) {
        ConsoleLine(L"생성 완료: " + job.savedPath + L" (인식 언어 " +
                    Utf8ToWide(job.detectedLang) + L", 자막 " +
                    std::to_wstring(job.cueCount) + L"줄" +
                    (job.modelDownloaded ? L", 모델 다운로드함" : L"") +
                    L")");
        return 0;
    }
    if (job.state == 2) {
        ConsoleLine(L"취소됨");
        return 2;
    }
    ConsoleLine(job.message.empty() ? L"음성인식 자막 생성 실패"
                                    : job.message);
    return 1;
}


// Headless batch subtitle translation (verification / scripting):
//   EasyPlayer.exe --batch-translate-subtitles <file-or-folder> [...]
// Folders expand recursively to subtitle files. Each result is saved
// next to its source with the menu naming rule; already-target files
// are skipped and reported. Exit: 0 all done/skipped, 1 any failure.
static int RunBatchTranslateCli(const std::vector<std::wstring>& paths) {
    std::vector<std::wstring> files;
    for (auto& path : paths) {
        DWORD attr = GetFileAttributesW(path.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES &&
            (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            auto found = CollectSubtitleFiles(path);
            files.insert(files.end(), found.begin(), found.end());
        } else if (IsSubtitleFile(path)) {
            files.push_back(path);
        } else {
            ConsoleLine(L"자막 파일이 아닙니다: " + path);
        }
    }
    if (files.empty()) {
        ConsoleLine(L"번역할 자막 파일이 없습니다.");
        return 1;
    }
    if (!StartServer()) {
        ConsoleLine(L"로컬 서버 시작 실패");
        return 1;
    }
    ConsoleLine(L"일괄 번역 시작: 자막 " + std::to_wstring(files.size()) +
                L"개 → " + LangLabelForTarget(g_set.translateLang) +
                L" (" + Utf8ToWide(g_set.subFileFormat) + L")");
    std::atomic<bool> cancel{false};
    std::wstring lastText;
    auto results = RunBatchTranslate(
        files, g_set.translateLang, g_set.subTranslateSource,
        g_set.subFileFormat, cancel,
        [&](int pct, const std::wstring& text) {
            std::wstring line =
                L"[" + std::to_wstring(pct) + L"%] " + text;
            if (line != lastText) {
                lastText = line;
                ConsoleLine(line);
            }
        });
    int done = 0, skipped = 0, failed = 0;
    for (auto& r : results) {
        if (r.state == 1) {
            done++;
            ConsoleLine(L"완료: " + r.input + L" → " + r.output);
        } else if (r.state == 4 || r.state == 5) {
            skipped++;
            ConsoleLine((r.state == 4
                             ? L"건너뜀 (이미 " +
                                   LangLabelForTarget(
                                       g_set.translateLang) +
                                   L"): "
                             : L"건너뜀 (기존 파일 유지): ") +
                        r.input);
        } else {
            failed++;
            ConsoleLine(L"실패: " + r.input + L" — " + r.message);
        }
    }
    ConsoleLine(L"일괄 번역 결과: 성공 " + std::to_wstring(done) +
                L"개, 건너뜀 " + std::to_wstring(skipped) + L"개, 실패 " +
                std::to_wstring(failed) + L"개");
    g_running = false;
    return failed ? 1 : 0;
}

// Headless edited-subtitle save (verification / scripting):
//   EasyPlayer.exe --save-subtitle <input> <output.smi|.srt> [delayMs]
// Loads the input subtitle, bakes the delay into the timings and
// writes the output (extension picks SMI/SRT). Exit: 0 saved, 1 error.
static int RunSaveSubtitleCli(const std::wstring& input,
                              const std::wstring& output,
                              long long delayMs) {
    std::vector<SubCue> cues = LoadSubtitleFileCues(input);
    if (cues.empty()) {
        ConsoleLine(L"자막 텍스트를 읽지 못했습니다: " + input);
        return 1;
    }
    if (!SaveEditedSubtitleFile(output, cues, delayMs, "ko")) {
        ConsoleLine(L"자막 저장 실패: " + output);
        return 1;
    }
    ConsoleLine(L"수정된 자막 저장: " + output + L" (자막 " +
                std::to_wstring(cues.size()) + L"줄, 지연 " +
                std::to_wstring(delayMs) + L"ms 적용)");
    return 0;
}

// ---------- bench (performance measurement, no GUI) ----------
// EasyPlayer.exe --bench <media-file>
// Measures the hot paths a user feels: mpv init, file open to
// duration, seek settle, menu build, folder collect/sort of 1000
// files, settings save/load, and whisper tiny/small transcription
// of the given file. Writes D:\tmp\easyplayer_bench.log. Uses a
// temp settings file; user settings are untouched.
static int RunBench(const std::wstring& file) {
    g_selfTest = true;
    g_settingsPathOverride = L"D:\\tmp\\easyplayer_bench_settings.ini";
    DeleteFileW(g_settingsPathOverride.c_str());
    g_set = Settings();
    std::string log;
    auto line = [&](const std::string& s) { log += s + "\n"; };
    auto ms = [](long long a, long long b) { return b - a; };
    char b[512];
    long long t0 = NowMs();
    std::wstring err;
    bool dllOk = g_mpv.LoadDll(err);
    long long t1 = NowMs();
    bool initOk = dllOk && g_mpv.Init(nullptr, true, err);
    long long t2 = NowMs();
    snprintf(b, sizeof b, "mpv_load_dll_ms=%lld mpv_init_ms=%lld ok=%d",
             ms(t0, t1), ms(t1, t2), initOk ? 1 : 0);
    line(b);
    if (initOk && !file.empty()) {
        long long a = NowMs();
        g_mpv.Cmd({"loadfile", WideToUtf8(file)});
        double dur = 0;
        while (NowMs() - a < 10000) {
            dur = g_mpv.GetDouble("duration", 0);
            if (dur > 0) break;
            Sleep(5);
        }
        long long openMs = NowMs() - a;
        snprintf(b, sizeof b, "file_open_to_duration_ms=%lld duration=%.2f",
                 openMs, dur);
        line(b);
        g_mpv.SetProp("pause", "yes");
        double seeks[] = {5.0, 15.0, 25.0, 3.0, 20.0};
        long long total = 0;
        int n = 0;
        for (double target : seeks) {
            if (target >= dur) continue;
            char tb[64];
            snprintf(tb, sizeof tb, "%.3f", target);
            long long sa = NowMs();
            g_mpv.Cmd({"seek", tb, "absolute"});
            while (NowMs() - sa < 5000) {
                double pos = g_mpv.GetDouble("time-pos", 0);
                if (std::fabs(pos - target) < 0.25) break;
                Sleep(2);
            }
            total += NowMs() - sa;
            n++;
        }
        snprintf(b, sizeof b, "seek_settle_avg_ms=%lld seeks=%d",
                 n ? total / n : -1, n);
        line(b);
    }
    {
        long long a = NowMs();
        for (int i = 0; i < 200; i++) {
            HMENU m = BuildContextMenu();
            DestroyMenu(m);
        }
        snprintf(b, sizeof b, "context_menu_build_avg_us=%lld",
                 (NowMs() - a) * 1000 / 200);
        line(b);
    }
    {
        std::wstring dir = L"D:\\tmp\\easyplayer_bench_files";
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        for (int i = 0; i < 1000; i++) {
            std::wstring path = dir + L"\\ep" + std::to_wstring(i) + L".mkv";
            HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                   nullptr);
            if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        }
        long long a = NowMs();
        auto collected = CollectFolderMediaRecursive(dir);
        long long collectMs = NowMs() - a;
        g_playlist = collected;
        g_playIndex = 0;
        a = NowMs();
        SortPlaylist(false);
        long long sortMs = NowMs() - a;
        snprintf(b, sizeof b,
                 "folder_collect_1000_ms=%lld count=%zu sort_1000_ms=%lld",
                 collectMs, collected.size(), sortMs);
        line(b);
        for (auto& f : collected) DeleteFileW(f.c_str());
        RemoveDirectoryW(dir.c_str());
    }
    {
        long long a = NowMs();
        for (int i = 0; i < 100; i++) {
            SaveSettings();
            LoadSettings();
        }
        snprintf(b, sizeof b, "settings_save_load_avg_us=%lld",
                 (NowMs() - a) * 1000 / 100);
        line(b);
    }
    if (!file.empty()) {
        for (const char* model : {"tiny", "small"}) {
            if (!WhisperModelDownloaded(WhisperModelById(model))) {
                line(std::string("whisper_") + model + "_ms=skipped");
                continue;
            }
            WhisperJob job;
            job.mediaPath = file;
            job.modelId = model;
            job.langSetting = "auto";
            job.subFormat = "smi";
            job.outputOverride =
                L"D:\\tmp\\easyplayer_bench_" + Utf8ToWide(model) + L".smi";
            long long a = NowMs();
            bool ok = RunWhisperJob(job);
            snprintf(b, sizeof b, "whisper_%s_ms=%lld ok=%d cues=%d",
                     model, NowMs() - a, ok ? 1 : 0, job.cueCount);
            line(b);
            DeleteFileW(job.outputOverride.c_str());
        }
    }
    {
        PROCESS_MEMORY_COUNTERS pmc{};
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) {
            snprintf(b, sizeof b, "working_set_mb=%zu peak_mb=%zu",
                     pmc.WorkingSetSize / (1024 * 1024),
                     pmc.PeakWorkingSetSize / (1024 * 1024));
            line(b);
        }
    }
    HANDLE f = CreateFileW(L"D:\\tmp\\easyplayer_bench.log", GENERIC_WRITE,
                           0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(f, log.data(), (DWORD)log.size(), &w, nullptr);
        CloseHandle(f);
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        DWORD w = 0;
        WriteConsoleA(GetStdHandle(STD_OUTPUT_HANDLE), log.c_str(),
                      (DWORD)log.size(), &w, nullptr);
    }
    g_running = false;
    g_mpv.Shutdown();
    DeleteFileW(g_settingsPathOverride.c_str());
    g_settingsPathOverride.clear();
    return 0;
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
    GdiPlusGuard gdiPlus;
    (void)gdiPlus;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> files;
    bool selftest = false;
    std::wstring selftestFile;
    bool bench = false;
    std::wstring benchFile;
    std::vector<std::wstring> translateArgs;
    std::vector<std::wstring> whisperArgs;
    std::vector<std::wstring> batchArgs;
    std::vector<std::wstring> saveArgs;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--selftest") {
            selftest = true;
            if (i + 1 < argc && argv[i + 1][0] != L'-') selftestFile = argv[++i];
        } else if (a == L"--bench") {
            bench = true;
            if (i + 1 < argc && argv[i + 1][0] != L'-') benchFile = argv[++i];
        } else if (a == L"--translate-subtitle") {
            while (i + 1 < argc && translateArgs.size() < 4)
                translateArgs.push_back(argv[++i]);
        } else if (a == L"--whisper-subtitle") {
            while (i + 1 < argc && whisperArgs.size() < 5)
                whisperArgs.push_back(argv[++i]);
        } else if (a == L"--batch-translate-subtitles") {
            while (i + 1 < argc) batchArgs.push_back(argv[++i]);
        } else if (a == L"--save-subtitle") {
            while (i + 1 < argc && saveArgs.size() < 3)
                saveArgs.push_back(argv[++i]);
        } else if (a.rfind(L"--", 0) == 0) {
            // unknown switches ignored (installer --update handled by installer)
        } else {
            files.push_back(a);
        }
    }
    if (selftest) return RunSelfTest(selftestFile);
    if (bench) return RunBench(benchFile);
    if (!whisperArgs.empty())
        return RunWhisperSubtitleCli(
            whisperArgs[0],
            whisperArgs.size() > 1 ? whisperArgs[1] : L"",
            whisperArgs.size() > 2 ? WideToUtf8(whisperArgs[2]) : "",
            whisperArgs.size() > 3 ? WideToUtf8(whisperArgs[3]) : "",
            whisperArgs.size() > 4 ? WideToUtf8(whisperArgs[4]) : "");
    if (!batchArgs.empty()) return RunBatchTranslateCli(batchArgs);
    if (saveArgs.size() >= 2)
        return RunSaveSubtitleCli(
            saveArgs[0], saveArgs[1],
            saveArgs.size() > 2 ? _wtoi64(saveArgs[2].c_str()) : 0);
    if (translateArgs.size() >= 2)
        return RunTranslateSubtitleCli(
            translateArgs[0], translateArgs[1],
            translateArgs.size() > 2 ? WideToUtf8(translateArgs[2]) : "",
            translateArgs.size() > 3 ? WideToUtf8(translateArgs[3]) : "");

    // Single instance (일반 tab, default on): forward files to the
    // running player. Off: a second launch opens a new window with its
    // own Chrome profile (see ChromeProfileDir).
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"EasyPlayerSingleInstanceMutex");
    bool alreadyRunning = GetLastError() == ERROR_ALREADY_EXISTS;
    if (alreadyRunning && g_set.singleInstance) {
        if (ForwardToExistingInstance(files)) return 0;
        // Stale instance file / dead process: fall through and start.
        g_multiInstance = true;  // do not fight the other Chrome profile
    } else if (alreadyRunning) {
        g_multiInstance = true;
    }
    (void)mutex;

    g_prevCrash = WasRunningFlag(RunningFlagPath());
    MarkRunningFlag(RunningFlagPath());
    // Clean up a dedicated Chrome left by an abnormal exit before any
    // window/launch, so it cannot forward-duplicate into a visible
    // window when captions are turned on (v2.0.38).
    CleanupLeftoverChrome(alreadyRunning);
    // Never register/unregister on startup; only refresh our own ProgID
    // command path if the user already registered extensions.
    RefreshFileAssocOnStartup();
    g_rate = g_set.defaultRate;

    // Common Controls v6 (manifest) themed controls everywhere.
    INITCOMMONCONTROLSEX icc{sizeof(icc),
                             ICC_BAR_CLASSES | ICC_PROGRESS_CLASS |
                                 ICC_STANDARD_CLASSES};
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

    RegisterSettingsClass(inst);

    HWND hwnd = CreateWindowExW(0, L"EasyPlayerMain", L"EasyPlayer",
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                CW_USEDEFAULT, CW_USEDEFAULT,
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
    // Chrome is launched lazily (v2.0.30): only when captions are
    // saved on. With captions off, startup and playback never start
    // Chrome; turning captions on launches it then (ghost-hidden,
    // stream attached at the current position). Sound is always
    // native, so playback never waits on Chrome either way.
    if (g_set.captionOn && !EnsureChromeForCaptions()) {
        SetStatusNote(L"Google Chrome을 시작하지 못해 실시간 자막은 "
                      L"받을 수 없습니다. 영상과 소리는 정상 재생됩니다.");
    }
    // Keeps the caption bubble hidden/shown per the toggle, including
    // bubble windows Chrome creates later. Started even when Chrome
    // is not launched yet (it may be launched later by the toggle or
    // the caption settings page).
    StartCaptionBubbleGuard();
    ApplyVolume();
    ApplyMpvSettings();
    if (g_set.alwaysOnTop)
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (!files.empty()) {
        LoadFiles(files);
    } else if (g_set.startMode == 1 && !g_set.lastFile.empty() &&
               FileExists(g_set.lastFile)) {
        LoadFiles({g_set.lastFile});  // 마지막 파일 이어보기
    } else if (g_set.startMode == 2) {
        OpenDialog();  // 시작 시 파일 열기 창
    }
    StartUpdateLoop();  // honours updateAuto inside
    SetFocus(hwnd);
    RefreshUi();
    if (g_prevCrash && files.empty() && g_set.startMode != 1 &&
        !g_set.lastFile.empty() && FileExists(g_set.lastFile))
        SetStatusNote(L"이전 실행이 비정상 종료됐습니다. 우클릭 > 열기 > "
                      L"최근 파일에서 이어볼 수 있습니다: " +
                      BaseName(g_set.lastFile));

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        // Modeless progress/settings dialogs get dialog keyboard
        // handling (Tab/Esc/Enter) ONLY for messages aimed at them;
        // everything else (player keys included) goes straight
        // through. This is the v2.0.18 replacement for the nested
        // modal loops that ate playback keys.
        HWND dlg = nullptr;
        if (g_progressWnd && IsWindow(g_progressWnd) &&
            (msg.hwnd == g_progressWnd ||
             IsChild(g_progressWnd, msg.hwnd)))
            dlg = g_progressWnd;
        else if (g_settingsWnd && IsWindow(g_settingsWnd) &&
                 (msg.hwnd == g_settingsWnd ||
                  IsChild(g_settingsWnd, msg.hwnd)))
            dlg = g_settingsWnd;
        else if (g_subEditUi && g_subEditUi->dlg &&
                 IsWindow(g_subEditUi->dlg) &&
                 (msg.hwnd == g_subEditUi->dlg ||
                  IsChild(g_subEditUi->dlg, msg.hwnd)))
            dlg = g_subEditUi->dlg;
        if (dlg && IsDialogMessageW(dlg, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}
