# EasyPlayer v1.1.2 selftest verification (no GUI)
import json, os, subprocess, sys, time, urllib.request, urllib.error, winreg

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
      b"assocBtn" in body and b"EventSource" in body and b"sniffDirect" in body)
check("page drop plays immediately (no queue-only path)",
      b"started = true" in body and b"nowIdx < 0" not in body)
check("page upload wording explains local copy, not download",
      "가져오는 중".encode() in body and
      "인터넷 다운로드가 아닙니다".encode() in body and
      "전송 중".encode() not in body)
check("page matroska codec scan for copy-free drop playback",
      b"V_MPEG4/ISO/AVC" in body and b"A_DTS" in body)
exe_bytes = open(EXE,"rb").read()
check("exe autoplay policy flag",
      "autoplay-policy=no-user-gesture-required".encode("utf-16le") in exe_bytes)
check("exe aac_adtstoasc filter",
      "aac_adtstoasc".encode("utf-16le") in exe_bytes)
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

# upload path (drag & drop conversion-needed file)
data = open(os.path.join(DIR, "xvid.avi"), "rb").read()
st, _, body = req("/upload?name=up%20test.avi", method="POST", data=data, timeout=120)
up = json.loads(body).get("item", {}) if st == 200 else {}
check("upload item", st == 200 and up.get("mode") == "fullconv", up.get("mode"))
if up:
    # partial stream read then disconnect: ffmpeg must be cleaned up
    r = urllib.request.Request(base + f"/stream/{up['index']}?t=0&a={up['defaultAudio']}")
    with urllib.request.urlopen(r, timeout=60) as resp:
        chunk = resp.read(200000)
    check("upload stream partial", len(chunk) > 10000, len(chunk))
    time.sleep(2)
    st, _, _ = req("/heartbeat")
    check("server alive after disconnect", st == 200)
    check("no zombie ffmpeg", ffmpeg_count() == 0, ffmpeg_count())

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
    p1 = subprocess.Popen([EXE, "--instance-test", os.path.join(DIR, "direct.mp4")])
    inst = None
    for _ in range(100):
        if os.path.exists(inst_info):
            try: inst = json.load(open(inst_info))
            except Exception: inst = None
            if inst: break
        time.sleep(0.2)
    check("instance info published", bool(inst), inst and inst.get("pid"))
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

print("RESULT", "ALL PASS" if not fails else f"FAILURES: {fails}")
sys.exit(1 if fails else 0)
