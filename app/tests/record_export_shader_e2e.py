#!/usr/bin/env python3
"""Shaders on an existing recording, end to end with a real ffmpeg (#1274).

usage: record_export_shader_e2e.py <virtualjaguar> <vj_record_export_shader_gl_test> <rom> <preset.slangp>

1. Records a short lossless master headless (as record_export_e2e.py does).
2. Runs it through one bundled shader into the Share preset at 4x with the GL test tool's `export` mode (the --export-shader path on a
   hidden GL context): H.264 at 4x the master's size, the master's frame count, every picture at its own time (n / fps, as the master's),
   the audio the master's length and in step with the picture.  Prints the end-to-end throughput.
3. The same into the Lossless preset at 1x: the master's audio is copied (FLAC stays FLAC) and its length is the master's.
4. A silent input stays silent.
5. Again: a new, numbered name; nothing is overwritten.  A missing input fails its own job and leaves nothing.

Python 3 standard library only; no ffprobe.  Exit 77 (skip) when ffmpeg is not found or the tool skips (no GL, no librashader).
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

FRAMES = 120
LOSSLESS = "Lossless (FFV1 + FLAC, MKV)"
SHARE = "Share (H.264 MP4)"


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


def run(cmd, what, timeout=600, ok_codes=(0,)):
    try:
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
    except subprocess.TimeoutExpired:
        fail("%s did not finish within %d s" % (what, timeout))
    out = r.stdout.decode("utf-8", "replace")
    err = r.stderr.decode("utf-8", "replace")
    if r.returncode not in ok_codes:
        fail("%s exited %d\n%s\n%s" % (what, r.returncode, out, err))
    return r.returncode, out, err


def describe(ffmpeg, path):
    """(video codec, width, height, audio codec or "") from `ffmpeg -i`."""
    _, _, err = run([ffmpeg, "-hide_banner", "-i", path], "inspect " + path, ok_codes=(0, 1))
    m = re.search(r"Video: (\w+).*?, (\d+)x(\d+)[ ,\[]", err)
    if not m:
        fail("no video stream in " + path + "\n" + err)
    a = re.search(r"Audio: (\w+)", err)
    return m.group(1), int(m.group(2)), int(m.group(3)), a.group(1) if a else ""


def video_times(ffmpeg, path):
    """The presentation time of every decoded picture, in seconds, in order."""
    _, _, err = run([ffmpeg, "-hide_banner", "-i", path, "-map", "0:v:0", "-fps_mode", "passthrough", "-vf", "showinfo", "-f", "null", "-"],
                    "picture times of " + path)
    return [float(t) for t in re.findall(r"pts_time:\s*([-\d.]+)", err)]


def audio_seconds(ffmpeg, path):
    _, _, err = run([ffmpeg, "-hide_banner", "-stats", "-i", path, "-map", "0:a:0", "-f", "null", "-"], "decode audio of " + path)
    t = re.findall(r"time=(\d+):(\d+):([\d.]+)", err)
    if not t:
        fail("no audio in " + path + "\n" + err)
    h, m, s = t[-1]
    return int(h) * 3600 + int(m) * 60 + float(s)


def export(tool, out, shader, encoder, size, files, what, codes=(0,)):
    return run([tool, "export", out, shader, encoder, size] + files, what, 600, codes)


def main():
    if len(sys.argv) != 5:
        print("usage: record_export_shader_e2e.py <virtualjaguar> <tool> <rom> <preset.slangp>")
        return 2
    app, tool, rom, shader = sys.argv[1:5]
    ffmpeg = find_ffmpeg()
    if not ffmpeg:
        print("SKIP: ffmpeg not found")
        return 77
    work = tempfile.mkdtemp(prefix="vj_export_shader_e2e_")
    try:
        # A tool that skips (no GL context, no runtime) says so with 77: the whole test is skipped.
        probe = subprocess.run([tool, "export"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
        if probe.returncode == 77:
            print("SKIP: " + probe.stdout.decode("utf-8", "replace").strip())
            return 77

        master = os.path.join(work, "master.mkv")
        run([app, "--headless", "--frames", str(FRAMES), "--record", master, "--record-preset", LOSSLESS, rom], "recording the master")
        if not os.path.isfile(master):
            fail("the master was not written")
        mcodec, mw, mh, macodec = describe(ffmpeg, master)
        mtimes = video_times(ffmpeg, master)
        maudio = audio_seconds(ffmpeg, master)
        if mcodec != "ffv1" or len(mtimes) < FRAMES - 2 or macodec != "flac":
            fail("the master is %s/%s with %d pictures" % (mcodec, macodec, len(mtimes)))

        # --- Share at 4x ---------------------------------------------------------------------------------------------------------
        out = os.path.join(work, "out")
        t0 = time.time()
        _, stdout, stderr = export(tool, out, shader, SHARE, "4x", [master], "the shader export")
        took = time.time() - t0
        if stdout.count("export: OK ") != 1 or "export: 1 job(s), 0 failed" not in stdout:
            fail("the report lacks its OK line:\n%s\n%s" % (stdout, stderr))
        name = os.path.splitext(os.path.basename(shader))[0]
        path = os.path.join(out, "master %s.mp4" % name)
        if not os.path.isfile(path):
            fail("no output named '%s': %s" % (path, os.listdir(out) if os.path.isdir(out) else "no folder"))
        codec, w, h, acodec = describe(ffmpeg, path)
        if (codec, w, h) != ("h264", mw * 4, mh * 4):
            fail("the export is %s %dx%d, expected h264 %dx%d" % (codec, w, h, mw * 4, mh * 4))
        if acodec != "aac":
            fail("the export's audio is '%s': the MP4 cannot hold the master's FLAC, so it must be AAC" % acodec)
        times = video_times(ffmpeg, path)
        if len(times) != len(mtimes):
            fail("the export has %d pictures, the master %d" % (len(times), len(mtimes)))
        worst = max(abs(a - b) for a, b in zip(times, mtimes))
        if worst > 0.002:   # the master's times are in milliseconds, the export's in 1/15360 s: a picture is at its own time to a tick or two
            fail("a picture is %.4f s from its time in the master" % worst)
        aud = audio_seconds(ffmpeg, path)
        if abs(aud - maudio) > 0.1:
            fail("the export's audio is %.3f s, the master's %.3f s" % (aud, maudio))
        end_video = times[-1] + (times[-1] - times[-2])
        if abs(end_video - aud) > 0.1:
            fail("the picture ends at %.3f s and the audio at %.3f s: out of step" % (end_video, aud))
        print("THROUGHPUT end to end: %d pictures %dx%d -> %dx%d through %s into H.264 in %.1f s = %.1f frames/s (%s)"
              % (len(times), mw, mh, w, h, name, took, len(times) / took, stdout.strip().splitlines()[-1] if stdout else ""))

        # --- Lossless at 1x: the audio is copied ---------------------------------------------------------------------------------
        out1 = os.path.join(work, "out1")
        export(tool, out1, shader, LOSSLESS, "1x", [master], "the lossless shader export")
        path1 = os.path.join(out1, "master %s.mkv" % name)
        codec, w, h, acodec = describe(ffmpeg, path1)
        if (codec, w, h, acodec) != ("ffv1", mw, mh, "flac"):
            fail("the lossless export is %s %dx%d with %s audio" % (codec, w, h, acodec))
        times1 = video_times(ffmpeg, path1)
        if len(times1) != len(mtimes) or max(abs(a - b) for a, b in zip(times1, mtimes)) > 0.0015:
            fail("the lossless export's pictures are not at the master's times")
        if abs(audio_seconds(ffmpeg, path1) - maudio) > 0.02:
            fail("the lossless export's audio is %.3f s, the master's %.3f s" % (audio_seconds(ffmpeg, path1), maudio))

        # --- a silent input stays silent -----------------------------------------------------------------------------------------
        silent = os.path.join(work, "silent.mkv")
        run([ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc=s=64x48:r=25:d=2", "-c:v", "ffv1", silent], "making the silent source", 120)
        outs = os.path.join(work, "outs")
        export(tool, outs, shader, SHARE, "2x", [silent], "the silent export")
        paths = os.path.join(outs, "silent %s.mp4" % name)
        codec, w, h, acodec = describe(ffmpeg, paths)
        if (codec, w, h, acodec) != ("h264", 128, 96, ""):
            fail("the silent export is %s %dx%d with '%s' audio" % (codec, w, h, acodec))
        if len(video_times(ffmpeg, paths)) != 50:
            fail("the silent export lost pictures")

        # --- never over an existing file; a missing input fails alone ------------------------------------------------------------
        before = os.path.getsize(path)
        missing = os.path.join(work, "nothere.mkv")
        rc, stdout, stderr = export(tool, out, shader, SHARE, "4x", [master, missing], "the second export", codes=(1,))
        if not os.path.isfile(os.path.join(out, "master %s (2).mp4" % name)) or os.path.getsize(path) != before:
            fail("the second export did not write a numbered file or changed the first:\n" + stdout)
        if "export: FAIL %s [" % missing not in stderr or "does not exist" not in stderr or "export: 2 job(s), 1 failed" not in stdout:
            fail("the missing file was not reported:\n%s\n%s" % (stdout, stderr))
        if [f for f in os.listdir(out) if "nothere" in f]:
            fail("a failed job left an output")

        print("record_export_shader_e2e: OK (%d pictures, %.2f s of audio)" % (len(mtimes), maudio))
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
