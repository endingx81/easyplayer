# EasyPlayer v1.1.0 selftest verification (no GUI)
import json, os, subprocess, sys, time, urllib.request, urllib.error

EXE = r"D:\coding\visualstudio\easyplayer\bin\Release\EasyPlayer.exe"
FFPROBE = r"D:\coding\visualstudio\easyplayer\ffmpeg\ffprobe.exe"
DIR = r"D:\tmp\ep-test"
FILES = ["direct.mp4","remux.avi","xvid.avi","dts.mkv","test.ts","test.wmv",
         "prores.mov","test.flv","audio.wma","hevc_ac3.mkv"]
EXPECT_MODE = {"direct.mp4":"direct","remux.avi":"remux","xvid.avi":"fullconv",
               "dts.mkv":"audioconv","test.ts":"fullconv","test.wmv":"fullconv",
               "prores.mov":"fullconv","test.flv":"fullconv","audio.wma":"audioconv",
               "hevc_ac3.mkv":"fullconv"}
fails = []
def check(name, cond, extra=""):
    print(("PASS " if cond else "FAIL ") + name + ((" " + str(extra)) if extra else ""))
    if not cond: fails.append(name)

def ffmpeg_count():
    out = subprocess.run(["tasklist","/FI","IMAGENAME eq ffmpeg.exe","/FO","CSV","/NH"],
                         capture_output=True, text=True).stdout
    return out.count("ffmpeg.exe")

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
st, _, body = req("/playlist.json")
items = json.loads(body)
check("playlist count", len(items) == len(FILES), len(items))
by_name = {it["name"]: it for it in items}
for name, mode in EXPECT_MODE.items():
    it = by_name.get(name, {})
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
    it = by_name[name]
    if it["mode"] == "direct": continue
    st, hdr, body = req(f"/stream/{it['index']}?t=0&a={it['defaultAudio']}", timeout=120)
    outp = os.path.join(DIR, "out-" + name + ".mp4")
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

print("RESULT", "ALL PASS" if not fails else f"FAILURES: {fails}")
sys.exit(1 if fails else 0)
