#!/usr/bin/env python3
"""Batch export end to end with a real ffmpeg (#1273).

usage: record_export_e2e.py <virtualjaguar> <rom>

1. Records a short lossless master headless (as record_ffmpeg_e2e.py does).
2. `--export master.mkv` with three presets into a folder: the Lossless one decodes to exactly the master's frames, the Share one is
   H.264 at the preset's size with the master's frame count and audio length, the image sequence has every frame and audio.flac.
3. The same export again writes new, numbered names and leaves the first outputs and the master untouched.
4. A missing input fails that job (exit 1, a FAIL line, no output left) while a good file in the same run still succeeds.

Python 3 standard library only; no ffprobe.  Exit 77 (skip) when ffmpeg is not found.
"""
import glob
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile

FRAMES = 120
LOSSLESS = "Lossless (FFV1 + FLAC, MKV)"
SHARE = "Share (H.264 MP4)"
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


def run(cmd, what, timeout=300, ok_codes=(0,)):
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
    """(codec, width, height, duration seconds) of the first video stream, from `ffmpeg -i`."""
    _, _, err = run([ffmpeg, "-hide_banner", "-i", path], "inspect " + path, ok_codes=(0, 1))
    m = re.search(r"Video: (\w+).*?, (\d+)x(\d+)[ ,\[]", err)
    if not m:
        fail("no video stream in " + path + "\n" + err)
    d = re.search(r"Duration: (\d+):(\d+):([\d.]+)", err)
    secs = int(d.group(1)) * 3600 + int(d.group(2)) * 60 + float(d.group(3)) if d else 0.0
    return m.group(1), int(m.group(2)), int(m.group(3)), secs


def frame_count(ffmpeg, path):
    _, _, err = run([ffmpeg, "-hide_banner", "-stats", "-i", path, "-map", "0:v:0", "-fps_mode", "passthrough", "-f", "null", "-"],
                    "count frames of " + path)
    n = re.findall(r"frame=\s*(\d+)", err)
    return int(n[-1]) if n else -1


def audio_seconds(ffmpeg, path):
    _, _, err = run([ffmpeg, "-hide_banner", "-stats", "-i", path, "-map", "0:a:0", "-f", "null", "-"], "decode audio of " + path)
    t = re.findall(r"time=(\d+):(\d+):([\d.]+)", err)
    if not t:
        fail("no audio in " + path + "\n" + err)
    h, m, s = t[-1]
    return int(h) * 3600 + int(m) * 60 + float(s)


def frame_md5(ffmpeg, path):
    """The md5 of every decoded frame as bgr0 (the X byte differs between sources: framemd5 hashes the bytes, so convert to rgb24)."""
    _, out, _ = run([ffmpeg, "-v", "error", "-i", path, "-map", "0:v:0", "-fps_mode", "passthrough", "-pix_fmt", "rgb24", "-f", "framemd5", "-"],
                    "framemd5 of " + path)
    return [l.split(",")[-1].strip() for l in out.splitlines() if l and not l.startswith("#")]


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        h.update(f.read())
    return h.hexdigest()


def export(app, args, what, codes=(0,)):
    return run([app] + args, what, ok_codes=codes)


def main():
    if len(sys.argv) != 3:
        print("usage: record_export_e2e.py <virtualjaguar> <rom>")
        return 2
    app, rom = sys.argv[1], sys.argv[2]
    ffmpeg = find_ffmpeg()
    if not ffmpeg:
        print("SKIP: ffmpeg not found")
        return 77
    work = tempfile.mkdtemp(prefix="vj_export_e2e_")
    try:
        master = os.path.join(work, "master.mkv")
        run([app, "--headless", "--frames", str(FRAMES), "--record", master, "--record-preset", LOSSLESS, rom], "recording the master", 600)
        if not os.path.isfile(master):
            fail("the master was not written")
        mcodec, mw, mh, msecs = describe(ffmpeg, master)
        mframes = frame_count(ffmpeg, master)
        maudio = audio_seconds(ffmpeg, master)
        if mcodec != "ffv1" or mframes < FRAMES - 2:
            fail("the master is %s with %d frames" % (mcodec, mframes))
        master_md5 = frame_md5(ffmpeg, master)
        master_sha = sha(master)

        out = os.path.join(work, "out")
        _, stdout, stderr = export(app, ["--export", master, "--export-preset", LOSSLESS, "--export-preset", SHARE,
                                         "--export-preset", IMAGES, "--export-dir", out], "the export")
        if stdout.count("export: OK ") != 3 or "export: 3 job(s), 0 failed" not in stdout:
            fail("the report lacks three OK lines:\n%s\n%s" % (stdout, stderr))

        # Lossless: the same pictures, the same size, the same audio length.
        lossless = os.path.join(out, "master Lossless (FFV1 + FLAC, MKV).mkv")
        codec, w, h, _ = describe(ffmpeg, lossless)
        if (codec, w, h) != ("ffv1", mw, mh):
            fail("the lossless export is %s %dx%d, expected ffv1 %dx%d" % (codec, w, h, mw, mh))
        if frame_md5(ffmpeg, lossless) != master_md5:
            fail("the lossless export's frames differ from the master's")
        if abs(audio_seconds(ffmpeg, lossless) - maudio) > 0.05:
            fail("the lossless export's audio is %.3f s, the master's %.3f s" % (audio_seconds(ffmpeg, lossless), maudio))

        # Share: H.264, scaled by whole steps to at least 1080 lines, every frame, the audio's length.
        share = os.path.join(out, "master Share (H.264 MP4).mp4")
        scale = 1
        while mh * scale < 1080:
            scale += 1
        codec, w, h, _ = describe(ffmpeg, share)
        if (codec, w, h) != ("h264", mw * scale, mh * scale):
            fail("the share export is %s %dx%d, expected h264 %dx%d" % (codec, w, h, mw * scale, mh * scale))
        n = frame_count(ffmpeg, share)
        if n != mframes:
            fail("the share export has %d frames, the master %d" % (n, mframes))
        if abs(audio_seconds(ffmpeg, share) - maudio) > 0.1:
            fail("the share export's audio is %.3f s, the master's %.3f s" % (audio_seconds(ffmpeg, share), maudio))

        # Image sequence: a folder of numbered PNGs and the audio.
        seq = os.path.join(out, "master Image sequence (PNG + FLAC)")
        pngs = sorted(glob.glob(os.path.join(seq, "frame_*.png")))
        if len(pngs) != mframes:
            fail("the image sequence has %d frames, the master %d" % (len(pngs), mframes))
        if not os.path.isfile(os.path.join(seq, "audio.flac")):
            fail("the image sequence has no audio.flac")

        # Again: new names, nothing overwritten, the master untouched.
        before = sha(lossless)
        _, stdout, _ = export(app, ["--export", master, "--export-preset", LOSSLESS, "--export-dir", out], "the second export")
        if not os.path.isfile(os.path.join(out, "master Lossless (FFV1 + FLAC, MKV) (2).mkv")):
            fail("the second export did not write a numbered file:\n" + stdout)
        if sha(lossless) != before or sha(master) != master_sha:
            fail("an export changed an existing file")

        # With no --export-dir the output goes beside the input; a missing input fails its own job only.
        beside = os.path.join(work, "beside")
        os.makedirs(beside)
        shutil.copy(master, os.path.join(beside, "take.mkv"))
        missing = os.path.join(beside, "nothere.mkv")
        rc, stdout, stderr = export(app, ["--export", os.path.join(beside, "take.mkv"), "--export", missing, "--export-preset", LOSSLESS],
                                    "the export with a missing file", codes=(1,))
        if not os.path.isfile(os.path.join(beside, "take Lossless (FFV1 + FLAC, MKV).mkv")):
            fail("the export beside the input is missing")
        if stdout.count("export: OK ") != 1 or "export: 2 job(s), 1 failed" not in stdout:
            fail("unexpected report:\n%s\n%s" % (stdout, stderr))
        if "export: FAIL %s [%s]: The file nothere.mkv does not exist" % (missing, LOSSLESS) not in stderr:
            fail("the missing file was not reported:\n" + stderr)
        if os.path.exists(os.path.join(beside, "nothere Lossless (FFV1 + FLAC, MKV).mkv")):
            fail("a failed job left an output")
        # A frame rate with more than the two decimals ffmpeg prints (10/3 = 3.333...): 1000 frames in, 1000 out, which a rate of "3.33"
        # would not give.  Exported with the preset's rate unset, to a lossless file and an H.264 one.
        odd = os.path.join(work, "odd.mkv")
        run([ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc=s=64x48:r=10/3:d=300", "-f", "lavfi", "-i", "sine=d=300:r=44100",
             "-c:v", "ffv1", "-c:a", "flac", "-shortest", odd], "making the odd-rate source", 300)
        n_in = frame_count(ffmpeg, odd)
        if n_in != 1000:
            fail("the odd-rate source has %d frames, expected 1000" % n_in)
        oddout = os.path.join(work, "oddout")
        export(app, ["--export", odd, "--export-preset", LOSSLESS, "--export-preset", SHARE, "--export-dir", oddout], "the odd-rate export")
        for name in ("odd Lossless (FFV1 + FLAC, MKV).mkv", "odd Share (H.264 MP4).mp4"):
            n = frame_count(ffmpeg, os.path.join(oddout, name))
            if n != 1000:
                fail("%s has %d frames, the source 1000 (the frame rate was rounded)" % (name, n))

        # A file that asks for a quarter turn (display matrix): ffmpeg turns it upright, so the export is 90x160 and 9:16, not stretched.
        base = os.path.join(work, "base.mkv")
        run([ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc=s=160x90:r=25:d=2", "-c:v", "ffv1", base], "making the rotated source", 120)
        rot = os.path.join(work, "rot.mkv")
        run([ffmpeg, "-v", "error", "-display_rotation", "90", "-i", base, "-c", "copy", rot], "rotating the source", 120)
        rotout = os.path.join(work, "rotout")
        export(app, ["--export", rot, "--export-preset", LOSSLESS, "--export-preset", SHARE, "--export-dir", rotout], "the rotated export")
        for name, size in (("rot Lossless (FFV1 + FLAC, MKV).mkv", (90, 160)), ("rot Share (H.264 MP4).mp4", (630, 1120))):
            path = os.path.join(rotout, name)
            codec, w, h, _ = describe(ffmpeg, path)
            if (w, h) != size:
                fail("%s is %dx%d, expected %dx%d (the rotation was not followed)" % (name, w, h, size[0], size[1]))
            _, _, info = run([ffmpeg, "-hide_banner", "-i", path], "inspect " + name, ok_codes=(0, 1))
            if "DAR 9:16" not in info:
                fail("%s is not 9:16:\n%s" % (name, info))
            if "Display Matrix" in info:
                fail("%s still carries the rotation as side data" % name)

        # A preset of your own, found in the data folder named with --data-dir (without it the run reads the user's own folder).
        data = os.path.join(work, "data")
        os.makedirs(data)
        with open(os.path.join(data, "recording-presets.ini"), "w") as f:
            f.write("preset.My Double.container=mkv\npreset.My Double.videoEncoder=ffv1\npreset.My Double.pixFmt=bgr0\n"
                    "preset.My Double.audioCodec=flac\npreset.My Double.scaleMultiple=2\n")
        mine = os.path.join(work, "mine")
        export(app, ["--data-dir", data, "--export", master, "--export-preset", "My Double", "--export-dir", mine], "the export with a user preset")
        codec, w, h, _ = describe(ffmpeg, os.path.join(mine, "master My Double.mkv"))
        if (codec, w, h) != ("ffv1", mw * 2, mh * 2):
            fail("the user preset's export is %s %dx%d, expected ffv1 %dx%d" % (codec, w, h, mw * 2, mh * 2))
        # ... which another folder does not know: that is a usage error, not a failed job.
        empty = os.path.join(work, "emptydata")
        os.makedirs(empty)
        run([app, "--data-dir", empty, "--export", master, "--export-preset", "My Double", "--export-dir", mine], "the unknown preset", ok_codes=(2,))

        print("record_export_e2e: OK (%d frames, %.2f s)" % (mframes, maudio))
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
