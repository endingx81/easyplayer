# EasyPlayer v1.1.16 selftest verification (no GUI)
# NOTE: this Python script is a development test tool only. It is
# not shipped in the installer and never runs at playback time;
# runtime conversion is the C++ launcher spawning native ffmpeg.
import glob, hashlib, http.client, http.server, json, os, subprocess, sys, threading, time, urllib.request, urllib.error, winreg

EXE = r"D:\coding\visualstudio\easyplayer\bin\Release\EasyPlayer.exe"
FFPROBE = r"D:\coding\visualstudio\easyplayer\ffmpeg\ffprobe.exe"
DIR = r"D:\tmp\ep-test"
KOREAN_TS = os.path.join("한글 폴더 (1)", "테스트 영상 (1).mp4")  # MPEG-TS in .mp4 clothing
FILES = ["direct.mp4","remux.avi","xvid.avi","dts.mkv","test.ts","test.wmv",
         "prores.mov","test.flv","audio.wma","hevc_ac3.mkv", KOREAN_TS]
EXPECT_MODE = {"direct.mp4":"direct","remux.avi":"remux","xvid.avi":"fullconv",
               "dts.mkv":"audioconv","test.ts":"fullconv","test.wmv":"fullconv",
               "prores.mov":"fullconv","test.flv":"fullconv","audio.wma":"audioconv",
               "hevc_ac3.mkv":"fullconv", KOREAN_TS:"remux"}
fails = []
def check(name, cond, extra=""):
    print(("PASS " if cond else "FAIL ") + name + ((" " + str(extra)) if extra else ""))
    if not cond: fails.append(name)

def ffmpeg_count():
    out = subprocess.run(["tasklist","/FI","IMAGENAME eq ffmpeg.exe","/FO","CSV","/NH"],
                         capture_output=True, text=True).stdout
    return out.count("ffmpeg.exe")

# Korean path + spaces/parens, MPEG-TS container with an .mp4 name
# (the exact shape of the v1.1.0 playback failure: ADTS AAC copy).
kpath = os.path.join(DIR, KOREAN_TS)
os.makedirs(os.path.dirname(kpath), exist_ok=True)
ffmpeg_exe = r"D:\coding\visualstudio\easyplayer\ffmpeg\ffmpeg.exe"
subprocess.run([ffmpeg_exe,"-hide_banner","-loglevel","error","-nostdin","-y",
                "-f","lavfi","-i","testsrc2=size=640x360:rate=30:duration=8",
                "-f","lavfi","-i","sine=frequency=440:duration=8",
                "-c:v","libx264","-pix_fmt","yuv420p","-c:a","aac","-ac","2",
                "-shortest","-f","mpegts",kpath], check=True)

# Same-name sidecar subtitle for direct.mp4 (CP949 like real Korean
# .srt files): must auto-load when subtitles are on (v1.1.9).
with open(os.path.join(DIR, "direct.srt"), "w", encoding="cp949") as _f:
    _f.write("1\n00:00:00,500 --> 00:00:04,000\n같은이름 자막 테스트 SidecarHello\n\n")

info = os.path.join(DIR, "info.txt")
if os.path.exists(info): os.remove(info)
args = [EXE, "--selftest-info=" + info] + [os.path.join(DIR, f) for f in FILES]
proc = subprocess.Popen(args)
port = token = None
for _ in range(100):
    if os.path.exists(info):
        txt = open(info).read()
        for line in txt.splitlines():
            if line.startswith("PORT="):
                kv = dict(p.split("=",1) for p in line.split())
                port, token = int(kv["PORT"]), kv["TOKEN"]
        if port: break
    time.sleep(0.2)
check("server starts", bool(port), f"port={port}")
base = f"http://127.0.0.1:{port}/{token}"

def req(path, method="GET", data=None, headers=None, timeout=60):
    r = urllib.request.Request(base + path, data=data, method=method,
                               headers=headers or {})
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            return resp.status, resp.headers, resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.headers, e.read()

def probe(path):
    out = subprocess.run([FFPROBE,"-v","error","-show_entries",
                          "format=duration:stream=codec_type,codec_name",
                          "-of","json",path], capture_output=True, text=True).stdout
    return json.loads(out)

# page + playlist + modes
st, _, body = req("/")
check("page 200", st == 200 and b"modeBadge" in body and b"open-dialog" in body)
check("page assoc toggle + events + sniff",
      b"assocChk" in body and b"EventSource" in body and b"sniffDirect" in body)
check("page drop plays immediately (no queue-only path)",
      b"started = true" in body and b"nowIdx < 0" not in body)
check("page drop plays immediately, copy silent in background",
      b"upload-begin" in body and b"startUpload" in body)
# v1.1.6: the background copy is never shown. No indicator element,
# no copy wording anywhere in the page; only real buffering shows.
check("ui no copy indicator or copy wording",
      b"upWrap" not in body and b"updateUploadIndicator" not in body and
      "가져오는 중".encode() not in body and
      "백그라운드".encode() not in body and
      "복사".encode() not in body and
      "전송 중".encode() not in body)
bin_files = os.listdir(r"D:\coding\visualstudio\easyplayer\bin\Release")
check("no python in shipped bin folder",
      not any(f.lower().endswith((".py", ".pyc")) for f in bin_files), bin_files)
# v1.1.7 UI: standard player layout (open, play/pause, skip left;
# rate, audio, one CC button, playlist, volume at the right end,
# fullscreen, settings), all subtitle controls behind the CC menu,
# first text subtitle track auto-selected, subtitles cleared on
# file switch. v1.1.6: compact icon-only main bar, right-click
# program menu. v1.1.5: frequent playback controls on
# the main bar; the
# settings window holds true settings only (file association, skip
# interval, Chrome caption settings, shortcut help) and looks like
# a Windows program dialog. No prev/next file buttons. File open
# stays on the main bar.
import re as _re
_page = body.decode("utf-8", "replace")
_btn_row = _page.split('id="btnRow"', 1)[1].split('id="settingsMenuBtn"', 1)[0]
check("ui main bar has frequent playback controls",
      all(x in _btn_row for x in ("openBtn", "playBtn", "skipBackBtn",
                                  "skipFwdBtn", "muteBtn", "vol", "rate",
                                  "audioSel", "subToggleBtn",
                                  "playlistBtn", "fsBtn")) and
      not any(x in _btn_row for x in ("prevBtn", "nextBtn", "subSel",
                                      "subBtn", "assocChk", "captionBtn",
                                      "skipSel")),
      len(_btn_row))
check("ui no prev/next buttons anywhere",
      b"prevBtn" not in body and b"nextBtn" not in body)
_order = [_btn_row.index('id="%s"' % x) for x in
          ("openBtn", "playBtn", "skipBackBtn", "skipFwdBtn", "rate",
           "audioSel", "subToggleBtn", "playlistBtn", "muteBtn", "vol",
           "fsBtn")]
check("ui standard layout order, volume at right end",
      _order == sorted(_order), _order)
check("ui play/pause button toggles icon",
      b"renderPlayBtn" in body and "⏸".encode() in body and
      b"$('playBtn').onclick = togglePlay" in body)
check("ui subtitle controls only behind CC menu",
      b"ccMenu" in body and b"renderCcMenu" in body and
      b"subSel" not in body and b"subBtn" not in body)
check("ui subtitle auto-select first text track",
      b"firstTextSub" in body and b"autoSubFor" in body and
      b"curSub = autoSubFor(it)" in body)
check("ui subtitles cleared on file switch (no lingering)",
      b"curSub = null;" in body and b"applySubSeq" in body and
      b"clearSubEl();" in body)
_settings = _page.split('id="settingsMenu"', 1)[1].split('id="bar"', 1)[0]
check("ui settings window holds true settings only",
      all(x in _settings for x in ("assocChk", "skipSel", "captionBtn",
                                   "settingsOk", "settingsCancel",
                                   "settingsClose", "fieldset")) and
      not any(('id="%s"' % x) in _settings for x in
              ("openBtn", "playBtn", "rate", "vol", "muteBtn", "audioSel",
               "subToggleBtn", "fsBtn", "playlistBtn")))
check("ui settings window windows-dialog look",
      b"settingsDlg" in body and b"dlgTitle" in body and
      b"#f0f0f0" in body and "확인".encode() in body and
      "취소".encode() in body)
check("ui keyboard arrows/space handler",
      b"arrowright" in body and b"arrowleft" in body and
      b"seekBy(skipSec)" in body and b"seekBy(-skipSec)" in body and
      b"togglePlay()" in body and b"escape" in body)
check("ui keyboard not trapped by sliders",
      b"tagName === 'INPUT' || e.target.tagName === 'SELECT') return" not in body and
      b"b.blur()" in body)
# v1.1.14: Enter toggles fullscreen on the player surface, but
# native Enter wins in settings/guide, with a menu open, and on a
# focused button/select; key repeat must not strobe fullscreen.
check("ui enter fullscreen toggle with native guards",
      b"k === 'enter'" in body and b"if (!e.repeat) toggleFs();" in body and
      b"ctxMenu').classList.contains('open')" in body and
      b"ccMenu').classList.contains('open')" in body and
      b"t.tagName === 'BUTTON' || t.tagName === 'SELECT'" in body and
      "Enter/F 전체화면".encode() in body and
      'title="전체화면 (Enter/F)"'.encode() in body and
      '<span class="ctxKey">Enter</span>'.encode() in body)
# v1.1.15: fullscreen is borderless window resizing via the
# launcher (no Chrome "press Esc" bubble; F11/API fullscreen both
# show it). Page must call toggle-fullscreen and track fsActive;
# Esc exits it only when no menu/settings is open; F11 toggles it.
check("ui borderless fullscreen via launcher",
      b"toggle-fullscreen" in body and b"fsActive" in body and
      b"if (!anyOpen && fsActive) toggleFs();" in body and
      b"k === 'f11'" in body and
      b"$('stage').requestFullscreen()" in body)  # API fallback only
# v1.1.16: fullscreen control bar auto-hides as a video overlay;
# mouse move shows it, idle hides it + cursor, pinned while
# paused/settings/menu/mouse-on-bar; windowed mode always shows.
check("ui fullscreen bar auto-hide overlay",
      b"body.fs #bar" in body and b"body.fs.barShow #bar" in body and
      b"hideCursor" in body and b"showBarTemp" in body and
      b"scheduleBarHide" in body and b"barPinned" in body and
      b"setFsActive" in body and b"mouseOnBar" in body)
check("ui video click never pauses",
      b"v.addEventListener('click'" not in body)
check("ui wheel volume anywhere + persistence",
      b"onWheelVolume" in body and
      b"window.addEventListener('wheel'" in body and
      b"capture: true" in body and b"passive: false" in body and
      b"closest('#settingsDlg')" in body and
      b"epVolume" in body and b"epSkipSec" in body)
# v1.1.9: no volume OSD on the video, playlist in its own window,
# drag video to move window, same-name sidecar subtitles auto-load,
# no ambiguous standalone label in the audio box.
# v1.1.12: volume slider widened 50% (56px -> 84px).
check("ui volume slider width 84px",
      b"#vol { width: 84px;" in body)
check("ui no volume OSD (slider position only)",
      b"volHud" not in body and b"showVolHud" not in body and
      b"volVal" not in body)
check("ui playlist separate window, no in-player panel",
      b'id="playlist"' not in body and b"open-playlist" in body and
      b"playlist-state" in body and b"play-pos" in body)
check("ui drag video moves window via launcher",
      b"move-window" in body and b"pointerdown" in body and
      b"setPointerCapture" in body and b"winDrag" in body)
check("ui sidecar subtitle auto-load",
      b"extSub" in body and b"ext-subtitle/" in body and
      b"autoSubFor" in body and b"bundleSub" in body and
      b"convert-subtitle" in body)
check("ui no standalone ambiguous audio label",
      "'기본'".encode() not in body and
      "오디오 트랙".encode() in body)
check("ui main bar compact icon-only buttons",
      _btn_row.count('class="iconBtn') >= 8 and
      'class="ctlLabel"' not in _page and
      "파일 열기</button>" not in _btn_row and
      "전체화면</button>" not in _btn_row and
      "재생목록</button>" not in _btn_row and
      "설정</button>" not in _btn_row and
      'title="파일 열기"' in _btn_row and
      'title="설정"' in _page)
check("ui subtitle CC button + menu, no off item in select",
      b"subToggleBtn" in body and b"toggleSubtitles" in body and
      b"epSubOn" in body and b"aria-pressed" in body and
      "자막 켜기".encode() in body and
      "자막 파일 불러오기".encode() in body and
      "off.textContent = '자막 끄기'".encode() not in body)
check("ui right-click program menu replaces browser menu",
      b"ctxMenu" in body and b"contextmenu" in body and
      b"openCtxMenu" in body and b"ctxSubCheck" in body and
      all(('data-act="%s"' % a) in _page for a in
          ("open", "play", "skipBack", "skipFwd", "sub", "fs", "settings")))
check("page matroska codec scan for copy-free drop playback",
      b"V_MPEG4/ISO/AVC" in body and b"A_DTS" in body)
exe_bytes = open(EXE,"rb").read()
check("exe autoplay policy flag",
      "autoplay-policy=no-user-gesture-required".encode("utf-16le") in exe_bytes)
check("exe aac_adtstoasc filter",
      "aac_adtstoasc".encode("utf-16le") in exe_bytes)
# v1.1.17: transcoded audio is loudness-normalized so quiet sources
# (measured -37 LUFS .mpg) are audible to Chrome Live Caption.
check("exe loudnorm transcoded audio",
      "loudnorm=I=-16:TP=-1.5:LRA=11".encode("utf-16le") in exe_bytes)
# v1.1.10: caption settings must open via the DevTools endpoint of
# the dedicated profile (Chrome drops chrome:// command-line URLs,
# so the old --new-window launch only opened a new tab). The POST
# itself is not called here: it would open a real settings tab in
# the user's running profile.
check("exe remote debugging port for caption settings",
      "--remote-debugging-port=0".encode("utf-16le") in exe_bytes)
check("exe cdp caption settings open",
      b"/json/new?chrome://settings/accessibility" in exe_bytes and
      "DevToolsActivePort".encode("utf-16le") in exe_bytes)
# v1.1.13: caption settings was slow because the DevTools HTTP
# endpoint is keep-alive and CdpHttp read until close, burning the
# 3s receive timeout per request (~6s total). It must stop at the
# Content-Length body end, and the button must show loading.
check("exe cdp stops at content-length body end",
      b"content-length:" in exe_bytes and b"chunked" in exe_bytes)
check("ui caption settings loading spinner",
      b"btnSpin" in body and b"captionOpening" in body and
      "자막 설정 여는 중".encode() in body)
# v1.1.13: playlist window narrow (280px), docked right, magnet.
check("exe playlist window narrow 280 + magnet endpoint",
      "--window-size=280,640".encode("utf-16le") in exe_bytes and
      b"magnet-state" in exe_bytes and b"playlistWidth" in exe_bytes)
# v1.1.11: update notice. Launcher checks versions.json (startup +
# 30 min), main-bar button appears only when a newer version exists
# (no popup), settings window holds current version/manual check/
# install, download is SHA-256 verified before the installer runs.
check("ui update button hidden until update available",
      'id="updateBtn"' in _btn_row and b"#updateBtn { display: none" in body and
      b"updateBtn" in body and b"refreshUpdate" in body)
check("ui settings update section",
      all(x in _settings for x in ("curVer", "updateStatus",
                                   "updateCheckBtn", "updateInstallBtn")) and
      "업데이트 확인".encode() in body)
check("exe update manifest + endpoints",
      "ai-open.kr/programs/versions.json".encode("utf-16le") in exe_bytes and
      b"update-status" in exe_bytes and b"update-install" in exe_bytes and
      "--wait-pid".encode("utf-16le") in exe_bytes)
st, _, body = req("/playlist.json")
items = json.loads(body)
check("playlist count", len(items) == len(FILES), len(items))
by_name = {it["name"]: it for it in items}
for name, mode in EXPECT_MODE.items():
    it = by_name.get(os.path.basename(name), {})
    check(f"mode {name}", it.get("mode") == mode,
          f"got={it.get('mode')} want={mode} dur={it.get('duration')}")
hevc = by_name["hevc_ac3.mkv"]
check("hevc audios", len(hevc["audios"]) == 2, hevc["audios"])
check("hevc subs text", len(hevc["subs"]) == 1 and hevc["subs"][0]["text"], hevc["subs"])

# v1.1.9: sidecar subtitle discovered + served as WebVTT (CP949 srt)
_direct = by_name["direct.mp4"]
check("sidecar extSub discovered",
      (_direct.get("extSub") or {}).get("name") == "direct.srt",
      _direct.get("extSub"))
st, _, body = req(f"/ext-subtitle/{_direct['index']}")
check("sidecar ext-subtitle vtt",
      st == 200 and b"WEBVTT" in body and b"SidecarHello" in body and
      "같은이름 자막".encode() in body, body[:120])
# ASS conversion through the server (dropped bundle .ass/.smi path)
_ass = ("[Script Info]\nScriptType: v4.00+\n\n[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, "
        "ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
        "Alignment, MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Arial,20,&H00FFFFFF,&H0000FFFF,&H00000000,&H00000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,10,10,10,1\n\n[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, "
        "MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:01.00,0:00:03.00,Default,,0,0,0,,AssHello\n")
st, _, body = req("/convert-subtitle?name=test.ass", method="POST",
                  data=_ass.encode("utf-8"))
check("convert-subtitle ass to vtt",
      st == 200 and b"WEBVTT" in body and b"AssHello" in body, body[:120])
# playlist separate window: page, state sync, play request, open
st, _, body = req("/playlist")
check("playlist window page",
      st == 200 and "재생목록".encode() in body and
      b"playlist-state" in body and b"playlist-play" in body)
st, _, body = req("/playlist-state", method="POST",
                  data=json.dumps({"items": [
                      {"name": "a.mp4", "mode": "직접 재생", "now": True},
                      {"name": "b.mkv", "mode": "전체 변환", "now": False}]
                  }).encode("utf-8"),
                  headers={"Content-Type": "application/json"})
check("playlist-state publish", st == 200, body[:80])
st, _, body = req("/playlist-state")
_pstate = json.loads(body)
check("playlist-state read back",
      st == 200 and len(_pstate.get("items", [])) == 2 and
      _pstate["items"][0]["now"] is True, _pstate)
st, _, body = req("/playlist-play", method="POST", data=b'{"pos":1}',
                  headers={"Content-Type": "application/json"})
check("playlist-play request", st == 200 and b'"ok":true' in body, body[:80])
st, _, body = req("/open-playlist", method="POST", data=b"{}")
check("open-playlist endpoint (selftest no window)",
      st == 200 and b'"ok":true' in body, body[:80])
# drag-to-move: delta accepted/echoed (no window in selftest)
st, _, body = req("/move-window", method="POST", data=b'{"dx":12,"dy":-7}',
                  headers={"Content-Type": "application/json"})
_mv = json.loads(body)
check("move-window delta endpoint",
      st == 200 and _mv.get("dx") == 12 and _mv.get("dy") == -7 and
      "moved" in _mv, _mv)
st, _, body = req("/move-window")
check("move-window GET 405", st == 405)
st, _, body = req("/toggle-fullscreen", method="POST",
                  data=b'{"iw":884,"ih":611,"ow":900,"oh":650,"dpr":1}')
check("toggle-fullscreen endpoint (selftest no window)",
      st == 200 and b'"selftest":true' in body)
st, _, body = req("/toggle-fullscreen")
check("toggle-fullscreen GET 405", st == 405)

# direct range + security regressions
st, hdr, body = req("/media/0", headers={"Range": "bytes=100-199"})
check("range 206", st == 206 and len(body) == 100 and
      hdr.get("Content-Range","").startswith("bytes 100-199/"), hdr.get("Content-Range"))
bad = urllib.request.Request(f"http://127.0.0.1:{port}/wrongtoken/playlist.json")
try:
    urllib.request.urlopen(bad, timeout=10); check("wrong token 403", False)
except urllib.error.HTTPError as e:
    check("wrong token 403", e.code == 403)
st, _, _ = req("/open-caption-settings", method="GET")
check("settings GET 405", st == 405)
st, _, _ = req("/open-dialog", method="GET")
check("open-dialog GET 405", st == 405)
st, _, body = req("/open-dialog", method="POST", data=b"")
check("open-dialog selftest", st == 200 and b"cancelled" in body, body[:80])

# converted streams: full download of 8s clips, probe result
for name in FILES:
    it = by_name[os.path.basename(name)]
    if it["mode"] == "direct": continue
    st, hdr, body = req(f"/stream/{it['index']}?t=0&a={it['defaultAudio']}", timeout=120)
    outp = os.path.join(DIR, "out-" + os.path.basename(name) + ".mp4")
    open(outp, "wb").write(body)
    pr = probe(outp)
    codecs = [(s["codec_type"], s["codec_name"]) for s in pr.get("streams", [])]
    dur = float(pr.get("format", {}).get("duration", 0))
    vcodec = [c for t, c in codecs if t == "video"]
    acodec = [c for t, c in codecs if t == "audio"]
    ok = st == 200 and len(body) > 10000 and 6.5 < dur < 9.5
    if name != "audio.wma": ok = ok and vcodec == ["h264"]
    ok = ok and acodec and acodec[0] in ("aac", "mp3")
    check(f"stream {name}", ok, f"bytes={len(body)} dur={dur:.2f} codecs={codecs}")

# seek: start at 5s of 8s clip -> ~3s output
it = hevc
st, _, body = req(f"/stream/{it['index']}?t=5&a={it['defaultAudio']}", timeout=120)
outp = os.path.join(DIR, "out-seek5.mp4"); open(outp, "wb").write(body)
dur = float(probe(outp).get("format", {}).get("duration", 0))
check("seek t=5 hevc (file 6.5s) duration~1.5", 0.8 < dur < 2.5, f"dur={dur:.2f} bytes={len(body)}")

# seek in copy modes (remux/audioconv restart transcodes video for accuracy)
for nm in ("remux.avi", "dts.mkv", "xvid.avi", "test.ts", "test.wmv", "prores.mov", "test.flv", "audio.wma"):
    it2 = by_name[nm]
    st, _, body = req(f"/stream/{it2['index']}?t=5&a={it2['defaultAudio']}", timeout=120)
    outp = os.path.join(DIR, "out-seek-" + nm + ".mp4"); open(outp, "wb").write(body)
    dur = float(probe(outp).get("format", {}).get("duration", 0))
    check(f"seek t=5 {nm} duration~3", 2.2 < dur < 4.0, f"dur={dur:.2f} bytes={len(body)}")

# second audio track selection (mp3 copy in fullconv)
second = [a for a in hevc["audios"] if a["index"] != hevc["defaultAudio"]][0]
st, _, body = req(f"/stream/{it['index']}?t=0&a={second['index']}", timeout=120)
outp = os.path.join(DIR, "out-audio2.mp4"); open(outp, "wb").write(body)
pr = probe(outp)
acodec = [s["codec_name"] for s in pr.get("streams", []) if s["codec_type"] == "audio"]
check("audio track 2 select", acodec == ["mp3"], acodec)

# embedded subtitle extraction
sub = hevc["subs"][0]
st, hdr, body = req(f"/subtitle/{it['index']}/{sub['index']}")
check("subtitle vtt", st == 200 and b"WEBVTT" in body and b"Hello subtitle" in body,
      body[:120])

# upload path (drag & drop conversion-needed file): item is created
# first (playback can start immediately), bytes copy in background.
data = open(os.path.join(DIR, "xvid.avi"), "rb").read()
st, _, body = req("/upload-begin", method="POST",
                  data=json.dumps({"name": "up test.avi", "size": len(data)}).encode(),
                  headers={"Content-Type": "application/json"})
up = json.loads(body).get("item", {}) if st == 200 else {}
check("upload-begin item immediate", st == 200 and up.get("uploading") is True
      and up.get("temp") is True and up.get("name") == "up test.avi", up)
st, _, body = req(f"/upload-data/{up['index']}", method="POST", data=data, timeout=120)
up2 = json.loads(body).get("item", {}) if st == 200 else {}
check("upload-data completes + mode", st == 200 and up2.get("mode") == "fullconv"
      and up2.get("uploading") is False, up2.get("mode"))
temp_token_dir = os.path.join(os.environ.get("TEMP", ""), "EasyPlayer", token)
check("temp copy exists while playing",
      bool(glob.glob(os.path.join(temp_token_dir, "*up test.avi"))),
      glob.glob(os.path.join(temp_token_dir, "*")))
if up:
    # partial stream read then disconnect: ffmpeg must be cleaned up
    r = urllib.request.Request(base + f"/stream/{up['index']}?t=0&a={up2['defaultAudio']}")
    with urllib.request.urlopen(r, timeout=60) as resp:
        chunk = resp.read(200000)
    check("upload stream partial", len(chunk) > 10000, len(chunk))
    time.sleep(2)
    st, _, _ = req("/heartbeat")
    check("server alive after disconnect", st == 200)
    check("no zombie ffmpeg", ffmpeg_count() == 0, ffmpeg_count())
    # file replaced -> temp copy deleted immediately, not at exit
    st, _, _ = req(f"/release/{up['index']}", method="POST", data=b"")
    time.sleep(0.5)
    check("release deletes temp copy on replacement", st == 200 and
          not glob.glob(os.path.join(temp_token_dir, "*up test.avi")),
          glob.glob(os.path.join(temp_token_dir, "*")))

# Big dropped file: first playable stream data must arrive long before
# the background copy finishes (identical behavior to dialog open).
# Upload is throttled to ~10MB/s to simulate a slow copy; the file is
# ~200MB of MPEG-TS (H.264+AAC, remux mode).
big = os.path.join(DIR, "big.ts")
if not os.path.exists(big) or os.path.getsize(big) < 150_000_000:
    subprocess.run([ffmpeg_exe,"-hide_banner","-loglevel","error","-nostdin","-y",
                    "-f","lavfi","-i","testsrc2=size=1920x1080:rate=30:duration=40",
                    "-f","lavfi","-i","sine=frequency=440:duration=40",
                    "-c:v","libx264","-preset","ultrafast","-b:v","40M",
                    "-pix_fmt","yuv420p","-c:a","aac","-ac","2",
                    "-shortest","-f","mpegts",big], check=True)
big_data = open(big, "rb").read()
big_total = len(big_data)
st, _, body = req("/upload-begin", method="POST",
                  data=json.dumps({"name": "big.ts", "size": big_total}).encode(),
                  headers={"Content-Type": "application/json"})
big_item = json.loads(body)["item"]
sent = {"bytes": 0, "done_at": None, "status": None}
def throttled_upload():
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=180)
    conn.putrequest("POST", f"/{token}/upload-data/{big_item['index']}")
    conn.putheader("Content-Length", str(big_total))
    conn.endheaders()
    view = memoryview(big_data)
    for off in range(0, big_total, 1024*1024):
        chunk = view[off:off+1024*1024]
        conn.send(chunk)
        sent["bytes"] += len(chunk)
        time.sleep(0.1)  # ~10MB/s copy
    resp = conn.getresponse()
    sent["status"] = resp.status
    resp.read()
    sent["done_at"] = time.time()
    conn.close()
t_start = time.time()
up_thread = threading.Thread(target=throttled_upload, daemon=True)
up_thread.start()
def stream_first_chunk(path, timeout=180):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    conn.request("GET", f"/{token}" + path)
    resp = conn.getresponse()
    # read1 may return a tiny first packet; accumulate a playable amount
    chunk = b""
    while len(chunk) < 65536:
        part = resp.fp.read1(262144) if hasattr(resp.fp, "read1") else resp.read(262144)
        if not part:
            break
        chunk += part
    return conn, resp, chunk
conn, resp, chunk = stream_first_chunk(f"/stream/{big_item['index']}?t=0&a=-1")
t_first = time.time()
sent_at_first = sent["bytes"]
check("big drop: first stream data before copy done",
      resp.status == 200 and len(chunk) > 1000 and sent["done_at"] is None,
      f"first_byte_at={t_first-t_start:.2f}s sent={sent_at_first/1e6:.0f}MB/"
      f"{big_total/1e6:.0f}MB chunk={len(chunk)}")
check("big drop: copy fraction at first data < 50%",
      sent_at_first < big_total * 0.5,
      f"{sent_at_first/big_total*100:.0f}%")
conn.close()
time.sleep(1)
# Seek to 20s while the copy frontier is still well before it: the
# stream must buffer until the copy reaches there, then play, still
# before the whole copy completes.
conn, resp, chunk = stream_first_chunk(f"/stream/{big_item['index']}?t=20&a=-1")
t_seek = time.time()
sent_at_seek = sent["bytes"]
check("big drop: seek beyond frontier buffers then plays before copy done",
      resp.status == 200 and len(chunk) > 1000 and sent["done_at"] is None,
      f"seek_first_at={t_seek-t_start:.2f}s sent={sent_at_seek/1e6:.0f}MB/"
      f"{big_total/1e6:.0f}MB chunk={len(chunk)}")
conn.close()
up_thread.join(timeout=180)
t_done = sent["done_at"] or time.time()
print(f"MEASURE big.ts total={big_total} first_data={t_first-t_start:.2f}s "
      f"seek20_data={t_seek-t_start:.2f}s copy_done={t_done-t_start:.2f}s")
check("big upload completes", sent["status"] == 200, sent["status"])
st, _, body = req(f"/item/{big_item['index']}")
big_done = json.loads(body)["item"]
check("big item after copy: mode/duration exact",
      big_done.get("uploading") is False and big_done.get("mode") == "remux"
      and 38 < big_done.get("duration", 0) < 42,
      f"mode={big_done.get('mode')} dur={big_done.get('duration')}")
# seek after copy complete still works
st, _, body = req(f"/stream/{big_item['index']}?t=35&a={big_done['defaultAudio']}",
                  timeout=120)
outp = os.path.join(DIR, "out-big-seek35.mp4"); open(outp, "wb").write(body)
dur = float(probe(outp).get("format", {}).get("duration", 0))
check("big seek t=35 after copy duration~5", 3.5 < dur < 6.5,
      f"dur={dur:.2f} bytes={len(body)}")
st, _, _ = req(f"/release/{big_item['index']}", method="POST", data=b"")
time.sleep(0.5)
check("big temp copy deleted on release",
      not glob.glob(os.path.join(temp_token_dir, "*big.ts")),
      glob.glob(os.path.join(temp_token_dir, "*")))

# file association: explicit opt-in only. POST off must remove only
# EasyPlayer's own entries and leave the default program untouched.
def reg_exists(path):
    try:
        winreg.OpenKey(winreg.HKEY_CURRENT_USER, path).Close(); return True
    except OSError:
        return False
def userchoice(ext):
    try:
        k = winreg.OpenKey(winreg.HKEY_CURRENT_USER,
            rf"Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\{ext}\UserChoice")
        v = winreg.QueryValueEx(k, "ProgId")[0]; k.Close(); return v
    except OSError:
        return None
uc_before = {e: userchoice(e) for e in (".mp4",".mkv",".avi")}
st, _, body = req("/file-assoc")
assoc = json.loads(body)
check("file-assoc status", st == 200 and "registered" in assoc and "consented" in assoc, assoc)
st, _, body = req("/file-assoc", method="POST",
                  data=b'{"enabled":false}',
                  headers={"Content-Type":"application/json"})
assoc = json.loads(body)
check("file-assoc off via settings", st == 200 and not assoc["registered"]
      and not assoc["consented"], assoc)
check("progid removed", not reg_exists(r"Software\Classes\EasyPlayer.Video"))
check("applications key removed",
      not reg_exists(r"Software\Classes\Applications\EasyPlayer.exe"))
leftover = []
for ext in (".mp4",".mkv",".avi",".wmv",".mp3"):
    try:
        k = winreg.OpenKey(winreg.HKEY_CURRENT_USER,
                           rf"Software\Classes\{ext}\OpenWithProgids")
        try:
            winreg.QueryValueEx(k, "EasyPlayer.Video"); leftover.append(ext)
        except OSError:
            pass
        k.Close()
    except OSError:
        pass
check("openwith values removed", not leftover, leftover)
check("default program untouched",
      uc_before == {e: userchoice(e) for e in (".mp4",".mkv",".avi")}, uc_before)

# --register (easyinstall during install) must be a silent no-op:
# exit 0 fast, no window/server, and must NOT register file association.
def easyplayer_count():
    out = subprocess.run(["tasklist","/FI","IMAGENAME eq EasyPlayer.exe","/FO","CSV","/NH"],
                         capture_output=True, text=True).stdout
    return out.count("EasyPlayer.exe")
before = easyplayer_count()
t0 = time.time()
r = subprocess.run([EXE, "--register"], timeout=10)
elapsed = time.time() - t0
check("--register no-op exit", r.returncode == 0 and elapsed < 3,
      f"code={r.returncode} elapsed={elapsed:.2f}s")
check("--register did not register",
      not reg_exists(r"Software\Classes\EasyPlayer.Video"))
check("--register spawned no player", easyplayer_count() == before,
      f"before={before} after={easyplayer_count()}")

# bye -> process exits, temp upload cleaned
req("/bye")
try:
    proc.wait(timeout=15)
    check("process exits after bye", True, proc.returncode)
except subprocess.TimeoutExpired:
    check("process exits after bye", False)
    proc.kill()
temp_root = os.path.join(os.environ.get("TEMP", ""), "EasyPlayer", token)
check("temp upload cleaned", not os.path.exists(temp_root), temp_root)
check("no ffmpeg left", ffmpeg_count() == 0, ffmpeg_count())

# single instance: second launch forwards its file and exits, no 2nd window
if easyplayer_count() == 0:
    inst_info = os.path.join(os.environ["LOCALAPPDATA"], "EasyPlayer", "instance.json")
    if os.path.exists(inst_info): os.remove(inst_info)
    # leftover temp copy from a crashed previous run
    stale_dir = os.path.join(os.environ.get("TEMP", ""), "EasyPlayer", "stale-verify")
    os.makedirs(stale_dir, exist_ok=True)
    open(os.path.join(stale_dir, "junk.bin"), "wb").write(b"x" * 1024)
    p1 = subprocess.Popen([EXE, "--instance-test", os.path.join(DIR, "direct.mp4")])
    inst = None
    for _ in range(100):
        if os.path.exists(inst_info):
            try: inst = json.load(open(inst_info))
            except Exception: inst = None
            if inst: break
        time.sleep(0.2)
    check("instance info published", bool(inst), inst and inst.get("pid"))
    check("stale temp dir cleaned on launch", not os.path.exists(stale_dir), stale_dir)
    if inst:
        ibase = f"http://127.0.0.1:{inst['port']}/{inst['token']}"
        t0 = time.time()
        r2 = subprocess.run([EXE, "--instance-test", os.path.join(DIR, "remux.avi")],
                            timeout=20)
        check("second launch exits fast", r2.returncode == 0 and time.time()-t0 < 8,
              f"code={r2.returncode} elapsed={time.time()-t0:.2f}s")
        items = json.loads(urllib.request.urlopen(ibase+"/playlist.json", timeout=30).read())
        names = [it["name"] for it in items]
        check("forwarded file added to running instance",
              names == ["direct.mp4", "remux.avi"], names)
        r3 = subprocess.run([EXE, "--instance-test"], timeout=20)
        check("third launch (no file) exits", r3.returncode == 0, r3.returncode)
        check("still one player process", easyplayer_count() == 1, easyplayer_count())
        urllib.request.urlopen(ibase+"/bye", timeout=10).read()
        try:
            p1.wait(timeout=15)
            check("primary exits after bye", True, p1.returncode)
        except subprocess.TimeoutExpired:
            check("primary exits after bye", False); p1.kill()
        check("instance info removed", not os.path.exists(inst_info))
else:
    print("SKIP single-instance test: EasyPlayer already running")


# v1.1.11 update flow against a fake local versions.json: simulated
# current version 1.0.0, --update-no-launch so the installer is
# downloaded+verified but never executed.
_upd_setup = b"FAKE-EASYPLAYER-SETUP-" + b"x" * 4096
_upd = {"version": "9.9.9", "sha": hashlib.sha256(_upd_setup).hexdigest(),
        "fail": False}
class _UpdHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        if self.path == "/versions.json" and not _upd["fail"]:
            body = json.dumps({"programs": {"easyplayer": {
                "version": _upd["version"],
                "setup_url": f"http://127.0.0.1:{_upd_port}/setup.exe",
                "setup_sha256": _upd["sha"],
                "setup_size": len(_upd_setup)}}}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers(); self.wfile.write(body)
        elif self.path == "/setup.exe":
            self.send_response(200)
            self.send_header("Content-Length", str(len(_upd_setup)))
            self.end_headers(); self.wfile.write(_upd_setup)
        else:
            self.send_response(404); self.end_headers()
_upd_srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), _UpdHandler)
_upd_port = _upd_srv.server_address[1]
threading.Thread(target=_upd_srv.serve_forever, daemon=True).start()
_upd_info = os.path.join(DIR, "upd-info.txt")
if os.path.exists(_upd_info): os.remove(_upd_info)
_up = subprocess.Popen([EXE, "--selftest-info=" + _upd_info,
                        f"--update-manifest=http://127.0.0.1:{_upd_port}/versions.json",
                        "--update-current=1.0.0", "--update-no-launch"])
_ubase = None
for _ in range(100):
    if os.path.exists(_upd_info):
        for line in open(_upd_info).read().splitlines():
            if line.startswith("PORT="):
                kv = dict(x.split("=", 1) for x in line.split())
                _ubase = f"http://127.0.0.1:{kv['PORT']}/{kv['TOKEN']}"
        if _ubase: break
    time.sleep(0.2)
check("update selftest server starts", bool(_ubase))
def _ureq(path, method="GET"):
    r = urllib.request.Request(_ubase + path, method=method,
                               data=b"{}" if method == "POST" else None)
    try:
        with urllib.request.urlopen(r, timeout=30) as resp:
            raw = resp.read()
            try: return resp.status, json.loads(raw or b"{}")
            except Exception: return resp.status, {}
    except urllib.error.HTTPError as e:
        return e.code, {}
def _uwait(states, timeout=30):
    t0 = time.time(); d = {}
    while time.time() - t0 < timeout:
        _, d = _ureq("/update-status")
        if d.get("state") in states: return d
        time.sleep(0.3)
    return d
if _ubase:
    st, d = _ureq("/update-status")
    check("update status current version", st == 200 and
          d.get("current") == "1.0.0", d)
    st, _ = _ureq("/update-check")
    check("update-check GET 405", st == 405)
    _ureq("/update-check", "POST")
    d = _uwait({"available", "uptodate", "error"})
    check("update detects newer version", d.get("state") == "available" and
          d.get("latest") == "9.9.9" and d.get("available"), d)
    _ureq("/update-install", "POST")
    d = _uwait({"ready", "error"})
    _tmp_setup = os.path.join(os.environ.get("TEMP", ""),
                              "aiopen_easyplayer_v9.9.9_Setup.exe")
    check("update download+hash ok, installer not launched (test)",
          d.get("state") == "ready" and os.path.exists(_tmp_setup) and
          open(_tmp_setup, "rb").read() == _upd_setup, d)
    if os.path.exists(_tmp_setup): os.remove(_tmp_setup)
    # hash mismatch: must refuse and delete the downloaded file
    _upd["version"] = "9.9.10"; _upd["sha"] = "0" * 64
    _ureq("/update-check", "POST")
    d = _uwait({"available", "error"})
    check("update detects 9.9.10", d.get("state") == "available", d)
    _ureq("/update-install", "POST")
    d = _uwait({"ready", "error"})
    _bad_setup = os.path.join(os.environ.get("TEMP", ""),
                              "aiopen_easyplayer_v9.9.10_Setup.exe")
    check("update hash mismatch refuses + deletes file",
          d.get("state") == "error" and not os.path.exists(_bad_setup) and
          "검증" in d.get("error", ""), d)
    # older manifest version: up to date, no update offered
    _upd["version"] = "0.9.0"
    _upd["sha"] = hashlib.sha256(_upd_setup).hexdigest()
    _ureq("/update-check", "POST")
    d = _uwait({"uptodate", "available", "error"})
    check("update older manifest is uptodate",
          d.get("state") == "uptodate" and not d.get("available"), d)
    # server error: quiet error state, nothing offered
    _upd["fail"] = True
    _ureq("/update-check", "POST")
    d = _uwait({"error", "available", "uptodate"})
    check("update server error is quiet error state",
          d.get("state") == "error" and not d.get("available"), d)
    _ureq("/bye")
    try:
        _up.wait(timeout=15)
        check("update selftest exits after bye", True, _up.returncode)
    except subprocess.TimeoutExpired:
        check("update selftest exits after bye", False); _up.kill()
_upd_srv.shutdown()


# v1.1.13 magnet: fake player/playlist windows in this session,
# a --magnet-test selftest instance watches them. Snap right,
# follow on player move, snap left, follow, undock when dragged
# far away. (Session 0 windows; the user's desktop is untouched.)
try:
    import ctypes
    from ctypes import wintypes
    _u32 = ctypes.windll.user32
    _u32.CreateWindowExW.argtypes = [wintypes.DWORD, wintypes.LPCWSTR,
        wintypes.LPCWSTR, wintypes.DWORD, ctypes.c_int, ctypes.c_int,
        ctypes.c_int, ctypes.c_int, wintypes.HWND, wintypes.HMENU,
        wintypes.HINSTANCE, wintypes.LPVOID]
    _u32.CreateWindowExW.restype = wintypes.HWND
    _u32.SetWindowPos.argtypes = [wintypes.HWND, wintypes.HWND,
        ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, wintypes.UINT]
    _u32.GetWindowRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
    _u32.DestroyWindow.argtypes = [wintypes.HWND]
    _u32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT,
                                  wintypes.WPARAM, wintypes.LPARAM]
    _cls = "EpMagnetTestWnd"
    class _WNDCLASS(ctypes.Structure):
        _fields_ = [("style", wintypes.UINT), ("lpfnWndProc", ctypes.c_void_p),
                    ("cbClsExtra", ctypes.c_int), ("cbWndExtra", ctypes.c_int),
                    ("hInstance", wintypes.HINSTANCE), ("hIcon", wintypes.HICON),
                    ("hCursor", wintypes.HANDLE), ("hbrBackground", wintypes.HBRUSH),
                    ("lpszMenuName", wintypes.LPCWSTR), ("lpszClassName", wintypes.LPCWSTR)]
    _wc = _WNDCLASS()
    _wc.lpfnWndProc = ctypes.cast(_u32.DefWindowProcW, ctypes.c_void_p)
    _wc.hInstance = ctypes.windll.kernel32.GetModuleHandleW(None)
    _wc.lpszClassName = _cls
    _u32.RegisterClassW(ctypes.byref(_wc))
    def _mkwin(title, x, y, w, h):
        return _u32.CreateWindowExW(0, _cls, title, 0x00CF0000 | 0x10000000,
                                    x, y, w, h, None, None, _wc.hInstance, None)
    def _rect(hwnd):
        r = wintypes.RECT()
        _u32.GetWindowRect(hwnd, ctypes.byref(r))
        return r.left, r.top, r.right, r.bottom
    def _move(hwnd, x, y):
        l, t, rr, bb = _rect(hwnd)
        _u32.SetWindowPos(hwnd, None, x, y, rr - l, bb - t, 0x0004 | 0x0010)
    # Windows live on a pumping thread, like Chrome's UI thread;
    # otherwise async SetWindowPos from the launcher never lands.
    _wins = {}
    def _pump():
        _wins["main"] = _mkwin("EasyPlayer", 100, 80, 700, 500)
        _wins["pl"] = _mkwin("재생목록 - EasyPlayer", 812, 80, 280, 500)
        _msg = wintypes.MSG()
        while _u32.GetMessageW(ctypes.byref(_msg), None, 0, 0) > 0:
            _u32.TranslateMessage(ctypes.byref(_msg))
            _u32.DispatchMessageW(ctypes.byref(_msg))
    _pump_t = threading.Thread(target=_pump, daemon=True)
    _pump_t.start()
    for _ in range(50):
        if _wins.get("main") and _wins.get("pl"): break
        time.sleep(0.1)
    _main_w = _wins.get("main"); _pl_w = _wins.get("pl")
    check("magnet fake windows created", bool(_main_w) and bool(_pl_w))
    _minfo = os.path.join(DIR, "magnet-info.txt")
    if os.path.exists(_minfo): os.remove(_minfo)
    _mp = subprocess.Popen([EXE, "--selftest-info=" + _minfo, "--magnet-test"])
    _mport = _mtoken = None
    for _ in range(50):
        if os.path.exists(_minfo):
            for _line in open(_minfo).read().splitlines():
                if _line.startswith("PORT="):
                    _kv = dict(x.split("=", 1) for x in _line.split())
                    _mport, _mtoken = int(_kv["PORT"]), _kv["TOKEN"]
            if _mport: break
        time.sleep(0.2)
    def _dock():
        try:
            with urllib.request.urlopen(
                    f"http://127.0.0.1:{_mport}/{_mtoken}/magnet-state",
                    timeout=5) as r:
                return json.loads(r.read()).get("dock")
        except Exception:
            return None
    def _wait_dock(want, timeout=4):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if _dock() == want: return True
            time.sleep(0.15)
        return _dock() == want
    # playlist left edge 812, player right edge 800: within snap
    # threshold, settles -> snaps right (gap closed)
    check("magnet snaps right", _wait_dock("right"), _dock())
    _pl0 = _rect(_pl_w); _mn0 = _rect(_main_w)
    check("magnet right gap closed", abs(_pl0[0] - _mn0[2]) <= 16,
          f"pl={_pl0} main={_mn0}")
    # player moves: docked playlist follows
    _move(_main_w, 150, 120)
    time.sleep(0.8)
    _pl1 = _rect(_pl_w); _mn1 = _rect(_main_w)
    check("magnet follows player move (right)",
          _dock() == "right" and abs(_pl1[0] - _mn1[2]) <= 16 and
          abs(_pl1[1] - _mn1[1]) <= 16, f"pl={_pl1} main={_mn1}")
    # drag playlist near the player's left side: snaps left
    _move(_main_w, 500, 120)
    time.sleep(0.8)
    _mn2 = _rect(_main_w)
    _move(_pl_w, _mn2[0] - 280 - 10, 120)
    check("magnet snaps left", _wait_dock("left"), _dock())
    _pl2 = _rect(_pl_w)
    check("magnet left gap closed", abs(_pl2[2] - _mn2[0]) <= 16,
          f"pl={_pl2} main={_mn2}")
    # player moves again: left-docked playlist follows
    _move(_main_w, 560, 160)
    time.sleep(0.8)
    _pl3 = _rect(_pl_w); _mn3 = _rect(_main_w)
    check("magnet follows player move (left)",
          _dock() == "left" and abs(_pl3[2] - _mn3[0]) <= 16 and
          abs(_pl3[1] - _mn3[1]) <= 16, f"pl={_pl3} main={_mn3}")
    # drag playlist far away: undocks and stays put
    _move(_pl_w, 60, 620)
    check("magnet undocks when dragged far", _wait_dock("none"), _dock())
    _pl4 = _rect(_pl_w)
    _move(_main_w, 600, 180)
    time.sleep(0.8)
    check("magnet undocked playlist stays", _rect(_pl_w) == _pl4,
          f"pl={_rect(_pl_w)} was={_pl4}")
    try:
        urllib.request.urlopen(
            f"http://127.0.0.1:{_mport}/{_mtoken}/bye", timeout=5).read()
    except Exception:
        pass
    try:
        _mp.wait(timeout=15)
    except subprocess.TimeoutExpired:
        _mp.kill()
    _u32.PostMessageW(_pl_w, 0x0010, 0, 0)   # WM_CLOSE
    _u32.PostMessageW(_main_w, 0x0010, 0, 0)
except Exception as _e:
    check("magnet test ran", False, repr(_e))

print("RESULT", "ALL PASS" if not fails else f"FAILURES: {fails}")
sys.exit(1 if fails else 0)
