#!/usr/bin/env python3
"""Recording end to end with a real ffmpeg (#1261).

usage: record_ffmpeg_e2e.py <virtualjaguar> <rom>

1. Runs 300 frames headless with the null backend and keeps its `record:` line (frame count, audio frame count and the
   FNV-1a hashes of the pixels and the PCM).
2. Records the same run with the lossless preset, decodes the file with ffmpeg and hashes what comes out the same way;
   frame count, audio frame count and both hashes must equal the null line.
3. Records the image-sequence preset and checks 300 numbered PNGs and audio.flac.
4. Records the default H.264/AAC preset for a few frames and checks the file decodes to that many frames.

Python 3 standard library only; no ffprobe.  Exit 77 (skip) when ffmpeg is not found.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading

FRAMES = 300
FNV_OFFSET = 2166136261
FNV_PRIME = 16777619
LOSSLESS = "Lossless (FFV1 + FLAC, MKV)"
IMAGES = "Image sequence (PNG + FLAC)"


def fail(msg):
    print("FAIL " + msg)
    sys.exit(1)


def find_ffmpeg():
    exe = shutil.which("ffmpeg")
    if exe:
        return exe
    for d in ("/opt/homebrew/bin", "/usr/local/bin", "/usr/bin", "/snap/bin",
              "C:\\ProgramData\\chocolatey\\bin", os.path.expanduser("~/scoop/shims")):
        for name in ("ffmpeg", "ffmpeg.exe"):
            p = os.path.join(d, name)
            if os.path.isfile(p) and os.access(p, os.X_OK):
                return p
    return None


DECODE_TIMEOUT = 300


def timed_out(what, secs):
    fail("%s did not finish within %d s" % (what, secs))


def run(cmd, what, timeout=600):
    try:
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
    except subprocess.TimeoutExpired:
        timed_out(what, timeout)
    out = r.stdout.decode("utf-8", "replace")
    err = r.stderr.decode("utf-8", "replace")
    if r.returncode != 0:
        fail("%s exited %d\n%s\n%s" % (what, r.returncode, out, err))
    return out, err


def vj(app, frames, extra, rom, what):
    cmd = [app, "--headless", "--frames", str(frames)] + extra + [rom]
    return run(cmd, what)


def fnv_bytes(h, data):
    """FNV-1a over `data`, continuing from `h`."""
    for b in data:
        h = ((h ^ b) * FNV_PRIME) & 0xFFFFFFFF
    return h


def start_decode(cmd):
    """ffmpeg with stdout piped to us; stderr goes to a temp file (an unread pipe could fill and stall it) and a
    watchdog kills it if it hangs, which ends the stdout read."""
    errf = tempfile.TemporaryFile()
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=errf)
    dog = threading.Timer(DECODE_TIMEOUT, p.kill)
    dog.daemon = True
    dog.start()
    return p, errf, dog


def finish_decode(p, errf, dog, what):
    code = p.wait()
    fired = not dog.is_alive() and code < 0
    dog.cancel()
    errf.seek(0)
    err = errf.read().decode("utf-8", "replace")
    errf.close()
    if fired:
        timed_out(what, DECODE_TIMEOUT)
    if code != 0:
        fail("%s failed\n%s" % (what, err))


def decode_video(ffmpeg, path, w, h):
    """FNV-1a over the decoded pixels as 4-byte BGRx with the fourth byte forced to 0, and the frame count."""
    cmd = [ffmpeg, "-v", "error", "-i", path, "-map", "0:v", "-fps_mode", "passthrough", "-f", "rawvideo",
           "-pix_fmt", "bgr0", "-"]
    p, errf, dog = start_decode(cmd)
    frame_bytes = w * h * 4
    hsh = FNV_OFFSET
    frames = 0
    while True:
        buf = p.stdout.read(frame_bytes)
        if not buf:
            break
        if len(buf) != frame_bytes:
            p.kill()
            fail("a decoded video frame was %d bytes, expected %d" % (len(buf), frame_bytes))
        data = bytearray(buf)
        data[3::4] = bytes(w * h)   # the X byte is padding: the null backend hashed it as 0
        hsh = fnv_bytes(hsh, data)
        frames += 1
    finish_decode(p, errf, dog, "decoding the video")
    return hsh, frames


def decode_audio(ffmpeg, path):
    cmd = [ffmpeg, "-v", "error", "-i", path, "-map", "0:a", "-f", "s16le", "-acodec", "pcm_s16le", "-ac", "2", "-"]
    p, errf, dog = start_decode(cmd)
    hsh = FNV_OFFSET
    nbytes = 0
    while True:
        buf = p.stdout.read(1 << 20)
        if not buf:
            break
        hsh = fnv_bytes(hsh, buf)
        nbytes += len(buf)
    finish_decode(p, errf, dog, "decoding the audio")
    if nbytes % 4:
        fail("decoded audio is not whole stereo frames (%d bytes)" % nbytes)
    return hsh, nbytes // 4


def stream_info(ffmpeg, path):
    """`ffmpeg -i` lists the streams on stderr (it then exits 1 for lack of an output)."""
    try:
        r = subprocess.run([ffmpeg, "-hide_banner", "-i", path], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
    except subprocess.TimeoutExpired:
        timed_out("ffmpeg -i " + path, 60)
    return r.stderr.decode("utf-8", "replace")


def size_of(info):
    m = re.search(r"Video: .*?, (\d{2,5})x(\d{2,5})", info)
    if not m:
        fail("could not read the video size from\n" + info)
    return int(m.group(1)), int(m.group(2))


def main():
    if len(sys.argv) != 3:
        print("usage: record_ffmpeg_e2e.py <virtualjaguar> <rom>")
        return 2
    app, rom = sys.argv[1], sys.argv[2]
    ffmpeg = find_ffmpeg()
    if not ffmpeg:
        print("SKIP: ffmpeg not found")
        return 77

    work = tempfile.mkdtemp(prefix="vj_record_e2e_")
    try:
        # 1. the null backend's line
        out, _ = vj(app, FRAMES, ["--record-backend", "null", "--record", os.path.join(work, "x.null")], rom, "null run")
        m = re.search(r"^record: video=(\d+) audio=(\d+) vhash=([0-9a-f]{8}) ahash=([0-9a-f]{8})$", out, re.M)
        if not m:
            fail("the null run printed no record: line\n" + out)
        null_line = m.group(0)
        nv, na, nvh, nah = int(m.group(1)), int(m.group(2)), m.group(3), m.group(4)
        if nv != FRAMES or na <= 0:
            fail("unexpected null counts: " + null_line)

        # 2. lossless recording, decoded
        mkv = os.path.join(work, "out.mkv")
        out, _ = vj(app, FRAMES, ["--record", mkv, "--record-preset", LOSSLESS], rom, "lossless run")
        m = re.search(r"^record: OK (.*) video=(\d+) audio=(\d+)$", out, re.M)
        if not m:
            fail("the lossless run printed no 'record: OK' line\n" + out)
        if m.group(1) != mkv or int(m.group(2)) != FRAMES or int(m.group(3)) != na:
            fail("the OK line disagrees with the null line\n  null: %s\n  ok:   %s" % (null_line, m.group(0)))
        if not os.path.isfile(mkv) or os.path.getsize(mkv) == 0:
            fail("out.mkv is missing or empty")
        info = stream_info(ffmpeg, mkv)
        if "Video: ffv1" not in info or "Audio: flac" not in info:
            fail("out.mkv has the wrong streams\n" + info)
        w, h = size_of(info)
        vh, vframes = decode_video(ffmpeg, mkv, w, h)
        ah, aframes = decode_audio(ffmpeg, mkv)
        got = "decoded: video=%d audio=%d vhash=%08x ahash=%08x" % (vframes, aframes, vh, ah)
        print(null_line)
        print(got)
        if vframes != nv:
            fail("decoded %d video frames, the null backend saw %d" % (vframes, nv))
        if aframes != na:
            fail("decoded %d audio frames, the null backend saw %d" % (aframes, na))
        if "%08x" % vh != nvh:
            fail("pixel hash %08x differs from the null backend's %s" % (vh, nvh))
        if "%08x" % ah != nah:
            fail("audio hash %08x differs from the null backend's %s" % (ah, nah))

        # 3. image sequence
        frames_dir = os.path.join(work, "frames")
        out, _ = vj(app, FRAMES, ["--record", frames_dir, "--record-preset", IMAGES], rom, "image sequence run")
        if "record: OK" not in out:
            fail("the image sequence run printed no 'record: OK' line\n" + out)
        names = sorted(os.listdir(frames_dir))
        want = ["frame_%06d.png" % i for i in range(1, FRAMES + 1)]
        pngs = [n for n in names if n.startswith("frame_")]
        if pngs != want:
            fail("image sequence has %d frames, expected %d (%s ... %s)" % (len(pngs), FRAMES, pngs[:1], pngs[-1:]))
        if "audio.flac" not in names:
            fail("audio.flac is missing from " + frames_dir)
        if os.path.getsize(os.path.join(frames_dir, "audio.flac")) == 0:
            fail("audio.flac is empty")
        with open(os.path.join(frames_dir, want[0]), "rb") as f:
            if f.read(8) != b"\x89PNG\r\n\x1a\n":
                fail("frame_000001.png is not a PNG")
        print("image sequence: %d frames and audio.flac" % len(pngs))

        # 4. the default H.264 + AAC preset, a few frames
        mp4 = os.path.join(work, "share.mp4")
        out, _ = vj(app, 60, ["--record", mp4], rom, "default preset run")
        if "record: OK" not in out:
            fail("the default preset run printed no 'record: OK' line\n" + out)
        info = stream_info(ffmpeg, mp4)
        if "Video: h264" not in info or "Audio: aac" not in info:
            fail("share.mp4 has the wrong streams\n" + info)
        w, h = size_of(info)
        try:
            p = subprocess.run([ffmpeg, "-v", "error", "-i", mp4, "-map", "0:v", "-fps_mode", "passthrough", "-f", "rawvideo",
                                "-pix_fmt", "yuv420p", "-"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=300)
        except subprocess.TimeoutExpired:
            timed_out("decoding share.mp4", 300)
        if p.returncode != 0:
            fail("decoding share.mp4 failed\n" + p.stderr.decode("utf-8", "replace"))
        fsize = w * h * 3 // 2
        if len(p.stdout) % fsize or len(p.stdout) // fsize != 60:
            fail("share.mp4 decoded to %.2f frames, expected 60" % (len(p.stdout) / fsize))

        print("PASS record_ffmpeg_e2e: lossless round trip is bit-exact (%d frames, %d audio frames)" % (vframes, aframes))
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
