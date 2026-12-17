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
6. The real `virtualjaguar --export ... --export-shader ...` (App::runExport, its hidden GL window), with a scratch --data-dir:
   - success, and config.ini in the data folder byte-identical afterwards (an export never rewrites settings);
   - no --data-dir: the user's data folder is read (their presets, ffmpeg setting) and left byte-identical, no temp folder, nothing under the home;
   - SIGINT and SIGTERM during a long export: a prompt, clean, non-zero exit and no partial output left;
   - a master whose video starts after its audio (and the other way): the copy keeps the gap, with the audio copied and re-encoded;
   - a variable-frame-rate master is refused in plain words.

Python 3 standard library only; no ffprobe.  Exit 77 (skip) when ffmpeg is not found or the tool skips (no GL, no librashader).
"""
import os
import re
import shutil
import signal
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


def first_pts(ffmpeg, path, kind):
    """Seconds of the first packet of the first `kind` ("v" or "a") stream, on the file's own timeline (the earliest stream starts at 0)."""
    _, out, _ = run([ffmpeg, "-hide_banner", "-v", "error", "-i", path, "-map", "0:%s:0" % kind, "-c", "copy", "-f", "framecrc", "-"],
                    "first %s time of %s" % (kind, path))
    tb = re.search(r"#tb 0: (\d+)/(\d+)", out)
    lines = [l for l in out.splitlines() if l and not l.startswith("#")]
    if not tb or not lines:
        fail("no %s packets in %s" % (kind, path))
    return int(lines[0].split(",")[2]) * int(tb.group(1)) / int(tb.group(2))


def app_export(app, data_dir, files, shader, encoder, size, out, what, codes=(0,), env=None, timeout=300):
    cmd = [app]
    if data_dir:
        cmd += ["--data-dir", data_dir]
    for f in files:
        cmd += ["--export", f]
    cmd += ["--export-shader", shader, "--export-preset", encoder, "--export-shader-size", size, "--export-dir", out]
    return run_env(cmd, what, timeout, codes, env)


def run_env(cmd, what, timeout=300, ok_codes=(0,), env=None):
    try:
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout, env=env)
    except subprocess.TimeoutExpired:
        fail("%s did not finish within %d s" % (what, timeout))
    o, e = r.stdout.decode("utf-8", "replace"), r.stderr.decode("utf-8", "replace")
    if r.returncode not in ok_codes:
        fail("%s exited %d\n%s\n%s" % (what, r.returncode, o, e))
    return r.returncode, o, e


def tree(path):
    found = []
    for root, _, files in os.walk(path):
        found += [os.path.join(root, f) for f in files]
    return found


def app_cases(app, ffmpeg, work, shader):
    name = os.path.splitext(os.path.basename(shader))[0]
    lavfi = lambda extra: [ffmpeg, "-hide_banner", "-v", "error", "-y"] + extra
    video = "testsrc2=size=160x120:rate=30:duration=2"
    audio = "sine=frequency=440:sample_rate=48000:duration=2"
    vl = os.path.join(work, "vl.mkv")   # the video starts 0.5 s after the audio
    al = os.path.join(work, "al.mkv")   # the audio starts 0.5 s after the video
    run(lavfi(["-f", "lavfi", "-itsoffset", "0.5", "-i", video, "-f", "lavfi", "-i", audio, "-c:v", "ffv1", "-c:a", "flac", vl]), "making vl", 120)
    run(lavfi(["-f", "lavfi", "-i", video, "-f", "lavfi", "-itsoffset", "0.5", "-i", audio, "-c:v", "ffv1", "-c:a", "flac", al]), "making al", 120)

    # --- success with a scratch data folder; the settings file is not touched ---------------------------------------------------------
    data = os.path.join(work, "appdata")
    os.makedirs(data)
    cfg = os.path.join(data, "config.ini")
    with open(cfg, "wb") as f:
        f.write(b"# mine\naudio.mute=1\n")
    with open(cfg, "rb") as f:
        before = f.read()
    out = os.path.join(work, "appout")
    _, stdout, stderr = app_export(app, data, [vl], shader, SHARE, "2x", out, "the app's shader export")
    if "export: OK " not in stdout or "export: 1 job(s), 0 failed" not in stdout:
        fail("the app's export did not report success:\n%s\n%s" % (stdout, stderr))
    got = os.path.join(out, "vl %s.mp4" % name)
    if not os.path.isfile(got) or describe(ffmpeg, got)[:3] != ("h264", 320, 240):
        fail("the app's export is missing or the wrong size: %s" % os.listdir(out))
    with open(cfg, "rb") as f:
        if f.read() != before:
            fail("the export rewrote config.ini in the data folder")

    # --- no --data-dir: the user's own data folder is READ (their presets, their configured ffmpeg) and never written ------------------
    # The default folder cannot be redirected by an environment variable on every OS (macOS ignores HOME), so the folder is made the portable
    # way: a directory with portable.txt and a link to the binary, whose data/ is then "the user's folder".  (Not on Windows: no links.)
    if os.name != "nt":
        home = os.path.join(work, "home")
        tmp = os.path.join(work, "tmp")
        port = os.path.join(work, "portable")
        for d in (home, tmp, os.path.join(port, "data")):
            os.makedirs(d)
        os.symlink(os.path.realpath(app), os.path.join(port, "vj"))
        open(os.path.join(port, "portable.txt"), "w").close()
        marker = os.path.join(work, "ffmpeg-was-used")
        wrapper = os.path.join(work, "my-ffmpeg")
        with open(wrapper, "w") as f:   # the ffmpeg of the user's settings: the real one, leaving a mark
            f.write('#!/bin/sh\ntouch "%s"\nexec "%s" "$@"\n' % (marker, ffmpeg))
        os.chmod(wrapper, 0o755)
        with open(os.path.join(port, "data", "config.ini"), "w") as f:
            f.write("record.ffmpeg=%s\n" % wrapper)
        with open(os.path.join(port, "data", "recording-presets.ini"), "w") as f:
            f.write("preset.Mine.container=mp4\npreset.Mine.videoEncoder=libx264\npreset.Mine.quality=23\npreset.Mine.speed=veryfast\n"
                    "preset.Mine.pixFmt=yuv420p\npreset.Mine.audioCodec=aac\npreset.Mine.audioKbps=160\n")
        def snapshot():
            snap = {}
            for f in tree(os.path.join(port, "data")):
                with open(f, "rb") as fh:
                    snap[os.path.relpath(f, port)] = fh.read()
            snap["<dirs>"] = sorted(os.path.relpath(r, port) for r, _, _ in os.walk(os.path.join(port, "data")))
            return snap
        before_user = snapshot()
        env = dict(os.environ, HOME=home, TMPDIR=tmp, XDG_DATA_HOME=os.path.join(home, ".local", "share"), XDG_CONFIG_HOME=os.path.join(home, ".config"))
        exe = os.path.join(port, "vj")
        o_plain = os.path.join(work, "userplain")
        rc, stdout, stderr = run_env([exe, "--export", vl, "--export-preset", "Mine", "--export-dir", o_plain], "a plain export with the user's own preset", 300, (0,), env)
        if "export: OK " not in stdout or not os.path.isfile(os.path.join(o_plain, "vl Mine.mp4")):
            fail("the user's own preset was not found without --data-dir:\n%s\n%s" % (stdout, stderr))
        if not os.path.exists(marker):
            fail("the ffmpeg of the user's settings (record.ffmpeg) was not the one used")
        o_user = os.path.join(work, "usershader")
        cmd = [exe, "--export", vl, "--export-shader", shader, "--export-preset", "Mine", "--export-shader-size", "1x", "--export-dir", o_user]
        rc, stdout, stderr = run_env(cmd, "a shader export with the user's own preset", 300, (0,), env)
        if not os.path.isfile(os.path.join(o_user, "vl %s.mp4" % name)):
            fail("the shader export with the user's own preset made nothing:\n%s\n%s" % (stdout, stderr))
        if snapshot() != before_user:
            fail("an export wrote into the user's data folder")
        if os.listdir(tmp):
            fail("an export left a temporary folder behind: %s" % os.listdir(tmp))
        stray = [f for f in tree(home) if "librashader" not in f]
        if stray:
            fail("the export wrote into the user's home: %s" % stray)
        rc, _, err = run_env([exe, "--export", vl, "--screenshot", os.path.join(work, "s.png")], "an export with a game-run flag", 60, (2,), env)
        if "--export runs on its own" not in err:
            fail("a game-run flag with --export was not refused: %s" % err)
    else:
        print("NOTE: the default-data-folder case needs a symlink and was left out on Windows")

    # --- a start offset between the video and the audio is kept ----------------------------------------------------------------------
    for src in (vl, al):
        delta = first_pts(ffmpeg, src, "v") - first_pts(ffmpeg, src, "a")
        for enc, ext in ((SHARE, "mp4"), (LOSSLESS, "mkv")):
            o = os.path.join(work, "off_%s_%s" % (os.path.basename(src), ext))
            app_export(app, data, [src], shader, enc, "1x", o, "the offset export")
            p = os.path.join(o, "%s %s.%s" % (os.path.splitext(os.path.basename(src))[0], name, ext))
            d2 = first_pts(ffmpeg, p, "v") - first_pts(ffmpeg, p, "a")
            if abs(d2 - delta) > 0.05:   # (AAC's priming is a few hundredths)
                fail("%s into %s: the video starts %.3f s from the audio, the master's %.3f s" % (os.path.basename(src), enc, d2, delta))
            if len(video_times(ffmpeg, p)) != 60:
                fail("%s into %s has %d pictures, not 60" % (os.path.basename(src), enc, len(video_times(ffmpeg, p))))

    # --- a variable frame rate is refused ---------------------------------------------------------------------------------------------
    vfr = os.path.join(work, "vfr.mkv")
    run(lavfi(["-f", "lavfi", "-i", video, "-vf", "select='lt(mod(n,10),8)'", "-fps_mode", "vfr", "-c:v", "ffv1", vfr]), "making the vfr master", 120)
    o = os.path.join(work, "vfrout")
    _, stdout, stderr = app_export(app, data, [vfr], shader, SHARE, "1x", o, "the vfr export", codes=(1,))
    if "not evenly spaced" not in stderr or (os.path.isdir(o) and os.listdir(o)):
        fail("a variable frame rate was not refused cleanly:\n%s\n%s" % (stderr, os.listdir(o) if os.path.isdir(o) else ""))

    # --- cover art in the file: the movie is exported, never the picture --------------------------------------------------------------
    # (Every muxer of this ffmpeg writes a cover after the movie's tracks, so "cover first" cannot be made here; the arguments are checked
    # for it in record_export_shader_unit.  This is the file as Matroska keeps it: a cover attached, the movie, the sound.)
    cover = os.path.join(work, "cover.png")
    run(lavfi(["-f", "lavfi", "-i", "color=c=red:s=64x64:d=1", "-frames:v", "1", cover]), "making a cover", 60)
    covered = os.path.join(work, "covered.mkv")
    run(lavfi(["-f", "lavfi", "-i", video, "-f", "lavfi", "-i", audio, "-c:v", "ffv1", "-c:a", "flac", "-attach", cover,
               "-metadata:s:t", "mimetype=image/png", "-metadata:s:t", "filename=cover.png", covered]), "making the covered master", 120)
    o = os.path.join(work, "coverout")
    app_export(app, data, [covered], shader, SHARE, "1x", o, "the covered shader export")
    got = os.path.join(o, "covered %s.mp4" % name)
    if describe(ffmpeg, got)[:3] != ("h264", 160, 120) or len(video_times(ffmpeg, got)) != 60:
        fail("the covered master's shader export is %s with %d pictures" % (describe(ffmpeg, got)[:3], len(video_times(ffmpeg, got))))
    run_env([app, "--data-dir", data, "--export", covered, "--export-preset", SHARE, "--export-dir", os.path.join(work, "coverplain")], "the covered plain export", 300)
    got = os.path.join(work, "coverplain", "covered %s.mp4" % SHARE)
    c, w, h, _ = describe(ffmpeg, got)
    if c != "h264" or w * 3 != h * 4 or len(video_times(ffmpeg, got)) != 60:
        fail("the covered master's plain export is %s %dx%d with %d pictures" % (c, w, h, len(video_times(ffmpeg, got))))

    # --- a preset with its own frame rate and a video that starts late: the start is kept, the gap is not filled with copies ------------
    data2 = os.path.join(work, "appdata2")
    os.makedirs(data2)
    with open(os.path.join(data2, "recording-presets.ini"), "w") as f:
        f.write("preset.Fps15.container=mp4\npreset.Fps15.videoEncoder=libx264\npreset.Fps15.quality=23\npreset.Fps15.speed=veryfast\n"
                "preset.Fps15.pixFmt=yuv420p\npreset.Fps15.fps=15\npreset.Fps15.audioCodec=aac\npreset.Fps15.audioKbps=160\n")
    o = os.path.join(work, "fpsout")
    app_export(app, data2, [vl], shader, "Fps15", "1x", o, "the 15 fps export of a late video")
    got = os.path.join(o, "vl %s.mp4" % name)
    n = len(video_times(ffmpeg, got))
    gap = first_pts(ffmpeg, got, "v") - first_pts(ffmpeg, got, "a")
    if not 29 <= n <= 31 or abs(gap - 0.5) > 0.08:
        fail("the 15 fps export has %d pictures (expected 30: 2 s of video) and the video starts %.3f s after the audio (expected 0.5)" % (n, gap))

    # --- a bad flag leaves no temporary folder behind ---------------------------------------------------------
    tmp3 = os.path.join(work, "tmp_badflag")
    os.makedirs(tmp3)
    rc, _, err = run_env([app, "--data-dir", data, "--export", vl, "--shader", "no-such-shader"], "an export with a bad --shader", 120, (2,), dict(os.environ, TMPDIR=tmp3))
    if os.listdir(tmp3):
        fail("a run that stopped on a bad flag left a temporary folder: %s" % os.listdir(tmp3))

    # --- a signal ends a long export promptly, cleanly, leaving nothing -------------------------------------------------------------
    long = os.path.join(work, "long.mkv")
    run(lavfi(["-f", "lavfi", "-i", "testsrc2=size=320x240:rate=25:duration=240", "-f", "lavfi", "-i", "sine=frequency=330:sample_rate=48000:duration=240",
               "-c:v", "ffv1", "-c:a", "flac", long]), "making the long master", 300)
    if os.name == "nt":   # (POSIX signal semantics: a Windows console sends Ctrl-C to the whole group, and SIGTERM kills outright)
        print("NOTE: the SIGINT / SIGTERM cases are POSIX only and were left out")
        return
    for sig, label in ((signal.SIGINT, "SIGINT"), (signal.SIGTERM, "SIGTERM")):
        o = os.path.join(work, "sig_" + label)
        tmp2 = os.path.join(work, "tmp_" + label)
        os.makedirs(tmp2)
        cmd = [app, "--data-dir", data, "--export", long, "--export-shader", shader, "--export-shader-size", "4x", "--export-dir", o]
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=dict(os.environ, TMPDIR=tmp2))
        try:
            deadline = time.time() + 60
            while time.time() < deadline and not (os.path.isdir(o) and os.listdir(o)) and proc.poll() is None:
                time.sleep(0.05)
            time.sleep(1.5)   # into the work: the decoder, the shader and the encoder are all running
            if proc.poll() is not None:
                fail("the long export ended before the %s: %s" % (label, proc.communicate()[1].decode("utf-8", "replace")))
            sent = time.time()
            proc.send_signal(sig)
            try:
                _, err = proc.communicate(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                fail("%s was ignored: the export was still running 15 s later" % label)
        finally:
            if proc.poll() is None:
                proc.kill()
        took = time.time() - sent
        if proc.returncode != 1:
            fail("after %s the app exited %s, not 1 (a cancelled job)\n%s" % (label, proc.returncode, err.decode("utf-8", "replace")))
        if took > 10:
            fail("%s took %.1f s to end the export" % (label, took))
        if (os.path.isdir(o) and os.listdir(o)) or os.listdir(tmp2):
            fail("after %s a partial output or the private data root is left: %s %s" % (label, os.listdir(o) if os.path.isdir(o) else "", os.listdir(tmp2)))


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

        app_cases(app, ffmpeg, work, shader)

        print("record_export_shader_e2e: OK (%d pictures, %.2f s of audio)" % (len(mtimes), maudio))
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
