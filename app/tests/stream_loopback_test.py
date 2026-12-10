#!/usr/bin/env python3
"""Streaming loopback end to end (#1275): a second ffmpeg is the ingest, the app streams a headless game to it.

    python3 -I stream_loopback_test.py APP ROM

Skips (exit 77) without ffmpeg or without its rtmp protocol.  No network beyond 127.0.0.1; the port is picked at run time.  Nothing here
asserts a tight wall-clock figure: the stream runs at the game's speed, and the checks allow generous margins.

Case 1: stream ~5 s, then check what the ingest received: H.264 + AAC, yuv420p, a key frame about every 2 s, audio and video of about the
        same length.
Case 2: the ingest is killed mid-stream: the app reconnects (it is told to try 2 times), gives up with a plain message and a non-zero
        exit, and the stream key appears nowhere in its output.
Both: the key (random hex) never appears in the app's stdout or stderr.
"""
import json
import os
import secrets
import shutil
import socket
import subprocess
import sys
import tempfile
import time

APP, ROM = sys.argv[1], sys.argv[2]
FFMPEG = os.environ.get("VJ_TEST_FFMPEG") or shutil.which("ffmpeg")
FFPROBE = os.environ.get("VJ_TEST_FFPROBE") or shutil.which("ffprobe")
SKIP = 77


def skip(why):
    print("SKIP stream_loopback: " + why)
    sys.exit(SKIP)


def fail(why):
    print("FAIL stream_loopback: " + why)
    sys.exit(1)


if not FFMPEG or not FFPROBE:
    skip("no ffmpeg / ffprobe on PATH")
prot = subprocess.run([FFMPEG, "-hide_banner", "-protocols"], capture_output=True, text=True).stdout
if "rtmp" not in prot.split("Output:")[-1].split() or "rtmp" not in prot.split("Output:")[0].split():
    skip("this ffmpeg has no rtmp protocol")


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def wait_listening(port, proc, secs=10):
    # The ingest accepts exactly one connection, so it is not probed by connecting: it is listening once the port can no longer be bound.
    end = time.time() + secs
    while time.time() < end:
        if proc.poll() is not None:
            return False
        s = socket.socket()
        try:
            s.bind(("127.0.0.1", port))
        except OSError:
            return True
        finally:
            s.close()
        time.sleep(0.1)
    return False


def start_ingest(port, key, out):
    # `-listen 1`: ffmpeg's rtmp protocol waits for one publisher.  The app's address is rtmp://127.0.0.1:PORT/live + "/" + key.
    p = subprocess.Popen([FFMPEG, "-hide_banner", "-loglevel", "warning", "-y", "-listen", "1", "-f", "flv", "-i",
                          "rtmp://127.0.0.1:%d/live/%s" % (port, key), "-c", "copy", "-f", "flv", out],
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return p


def write_config(d, port, extra=""):
    with open(os.path.join(d, "config.ini"), "w") as f:
        f.write("stream.service=custom\nstream.server=rtmp://127.0.0.1:%d/live\nstream.fps=30\nstream.max_lines=480\n"
                "stream.video_kbps=1500\nstream.encoder=libx264\n%s" % (port, extra))


def probe_packets(path):
    r = subprocess.run([FFPROBE, "-v", "error", "-show_entries", "packet=stream_index,codec_type,pts_time,flags", "-of", "json", path],
                       capture_output=True, text=True)
    return json.loads(r.stdout)["packets"]


def probe_streams(path):
    r = subprocess.run([FFPROBE, "-v", "error", "-show_entries", "stream=codec_name,codec_type,pix_fmt,width,height", "-of", "json", path],
                       capture_output=True, text=True)
    return json.loads(r.stdout)["streams"]


def env_for(key):
    e = dict(os.environ)
    e["VJ_STREAM_KEY"] = key
    return e


def app_cmd(d, port, frames):
    return [APP, "--headless", "--data-dir", d, "--frames", str(frames), "--stream", "rtmp://127.0.0.1:%d/live" % port, ROM]


work = tempfile.mkdtemp(prefix="vj_stream_loopback_")
procs = []
try:
    # ---- case 1: a stream that runs to the end -------------------------------------------------------------------------------------------------
    key = secrets.token_hex(12)
    port = free_port()
    d = os.path.join(work, "d1")
    os.makedirs(d)
    write_config(d, port)
    out = os.path.join(work, "got.flv")
    ing = start_ingest(port, key, out)
    procs.append(ing)
    if not wait_listening(port, ing):
        skip("the ingest ffmpeg would not listen (%s)" % ing.stdout.read().decode(errors="replace")[:200])
    app = subprocess.run(app_cmd(d, port, 300), env=env_for(key), capture_output=True, text=True, timeout=120)
    both = app.stdout + app.stderr
    if key in both:
        fail("the stream key is in the app's output")
    if app.returncode != 0 or "stream: OK" not in app.stdout:
        fail("the stream did not end well (exit %d):\n%s" % (app.returncode, both[-1500:]))
    try:
        ing.wait(timeout=30)
    except subprocess.TimeoutExpired:
        fail("the ingest did not see the stream end")
    ilog = ing.stdout.read().decode(errors="replace")
    if not os.path.exists(out) or os.path.getsize(out) < 1000:
        fail("the ingest wrote nothing (ffmpeg said: %s)" % ilog[-600:])
    st = probe_streams(out)
    v = [s for s in st if s["codec_type"] == "video"]
    a = [s for s in st if s["codec_type"] == "audio"]
    if not v or v[0]["codec_name"] != "h264" or v[0].get("pix_fmt") != "yuv420p":
        fail("video is not H.264 yuv420p: %r" % (v,))
    if not a or a[0]["codec_name"] != "aac":
        fail("audio is not AAC: %r" % (a,))
    pk = probe_packets(out)
    vp = [p for p in pk if p["codec_type"] == "video" and "pts_time" in p]
    ap = [p for p in pk if p["codec_type"] == "audio" and "pts_time" in p]
    vend = max(float(p["pts_time"]) for p in vp)
    aend = max(float(p["pts_time"]) for p in ap)
    if not (2.5 <= vend <= 9.0):
        fail("the video lasts %.2f s, expected about 5" % vend)
    if abs(vend - aend) > 1.5:
        fail("audio and video lengths differ: video %.2f s, audio %.2f s" % (vend, aend))
    keys = [float(p["pts_time"]) for p in vp if "K" in p.get("flags", "")]
    gaps = [b - a_ for a_, b in zip(keys, keys[1:])]
    if len(keys) < 2 or any(abs(g - 2.0) > 0.35 for g in gaps):
        fail("key frames are not every 2 s: %r" % (keys,))
    print("case 1 ok: video %.2f s, audio %.2f s, key frames at %s" % (vend, aend, ", ".join("%.2f" % k for k in keys)))

    # ---- case 2: the ingest dies mid-stream ----------------------------------------------------------------------------------------------------
    key2 = secrets.token_hex(12)
    port2 = free_port()
    d2 = os.path.join(work, "d2")
    os.makedirs(d2)
    write_config(d2, port2, "stream.max_reconnects=2\nstream.stall_seconds=2\n")
    out2 = os.path.join(work, "got2.flv")
    ing2 = start_ingest(port2, key2, out2)
    procs.append(ing2)
    if not wait_listening(port2, ing2):
        fail("the second ingest would not listen")
    app2 = subprocess.Popen(app_cmd(d2, port2, 3600), env=env_for(key2), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    procs.append(app2)
    end = time.time() + 30
    while time.time() < end and not (os.path.exists(out2) and os.path.getsize(out2) > 20000):
        if app2.poll() is not None:
            fail("the app ended before the ingest got data")
        time.sleep(0.2)
    else:
        if not (os.path.exists(out2) and os.path.getsize(out2) > 20000):
            fail("the ingest got no data")
    ing2.kill()
    ing2.wait()
    try:
        so, se = app2.communicate(timeout=90)
    except subprocess.TimeoutExpired:
        app2.kill()
        fail("the app kept going after the ingest was gone")
    both2 = so + se
    if key2 in both2:
        fail("the stream key is in the app's output after a lost connection")
    if app2.returncode != 1:
        fail("expected exit 1 after the stream gave up, got %d:\n%s" % (app2.returncode, both2[-1500:]))
    line = [l for l in both2.splitlines() if l.startswith("stream: FAIL")]
    if not line or "2 reconnect attempts" not in line[0]:
        fail("no plain failure message naming the reconnect attempts:\n%s" % both2[-1500:])
    print("case 2 ok: the app gave up with: %s" % line[0][len("stream: FAIL "):])
    # ---- case 3: nobody is listening, and the run ends before the retries are used up: that is a failure, never "OK" --------------------------------------
    key3 = secrets.token_hex(12)
    port3 = free_port()
    d3 = os.path.join(work, "d3")
    os.makedirs(d3)
    write_config(d3, port3)   # (the default 5 reconnects: 5 s of game is not enough to use them all)
    app3 = subprocess.run(app_cmd(d3, port3, 300), env=env_for(key3), capture_output=True, text=True, timeout=120)
    both3 = app3.stdout + app3.stderr
    if key3 in both3:
        fail("the stream key is in the output of a stream that never connected")
    if app3.returncode != 1 or "stream: FAIL" not in both3 or "stream: OK" in both3:
        fail("a stream that never connected must fail (exit %d):\n%s" % (app3.returncode, both3[-1500:]))
    print("case 3 ok: a stream that never connected failed")

    # ---- case 4: the window's code path (start through the ffmpeg check, hold while paused, one session at a time, stop), headless -------------------------
    key4 = secrets.token_hex(12)
    port4 = free_port()
    d4 = os.path.join(work, "d4")
    os.makedirs(os.path.join(d4, "data"))
    os.makedirs(os.path.join(d4, "out"))
    out4 = os.path.join(work, "got4.flv")
    ing4 = start_ingest(port4, key4, out4)
    procs.append(ing4)
    if not wait_listening(port4, ing4):
        fail("the fourth ingest would not listen")
    app4 = subprocess.run([APP, "--headless", "--frames", "10", "--data-dir", os.path.join(d4, "data"), "--record-backend", "ffmpeg",
                           "--record-ui-test", os.path.join(d4, "out"), "--stream", "rtmp://127.0.0.1:%d/live" % port4, ROM],
                          env=env_for(key4), capture_output=True, text=True, timeout=300)
    both4 = app4.stdout + app4.stderr
    if key4 in both4:
        fail("the stream key is in the output of the window-path check")
    if app4.returncode != 0 or "record-ui: OK" not in both4:
        fail("the window-path check failed (exit %d):\n%s" % (app4.returncode, both4[-1800:]))
    try:
        ing4.wait(timeout=30)
    except subprocess.TimeoutExpired:
        fail("the fourth ingest did not see the stream end")
    if not os.path.exists(out4) or not [s for s in probe_streams(out4) if s["codec_type"] == "video"]:
        fail("the window-path stream reached the ingest with no video")
    print("case 4 ok: the window's start, hold, one-session and stop paths")
    print("OK stream_loopback")
finally:
    for p in procs:
        if p.poll() is None:
            p.kill()
    shutil.rmtree(work, ignore_errors=True)
