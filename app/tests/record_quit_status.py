#!/usr/bin/env python3
"""A headless --record run that a quit signal ends (#1261): the exit status says whether the recording survived.

usage: record_quit_status.py <virtualjaguar> <rom>

A fake ffmpeg (a shell script, so POSIX only: exit 77 elsewhere) stands in.  The app runs a very long headless recording; once the
fake has been started for the encode (a marker file), the test waits a moment and sends SIGTERM.
  - a fake that dies at once: the recording fails.  A quit used to hide that behind exit 0; it must be 1, with the
    "record: FAIL" line, and the run must really have ended by the quit ("headless: quit requested").
  - a fake that reads everything and exits 0: a normal quit after a finished recording stays 0, with "record: OK".
Python 3 standard library only.
"""
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

APP_START_TIMEOUT = 180
QUIT_TIMEOUT = 90


def fail(msg):
    print("FAIL " + msg)
    sys.exit(1)


def run_case(app, rom, fixtures, name, encoder_body, want_rc, want_text):
    work = tempfile.mkdtemp(prefix="vj_record_quit_" + name + "_")
    try:
        os.makedirs(os.path.join(work, "data"))
        marker = os.path.join(work, "ran")
        fake = os.path.join(work, "my-ffmpeg")
        with open(fake, "w") as f:
            f.write("#!/bin/sh\n"
                    "case \"$*\" in\n"
                    "  *-version*) cat '%s/version_n6.txt'; exit 0 ;;\n"
                    "  *-encoders*) cat '%s/encoders_linux.txt'; exit 0 ;;\n"
                    "  *pipe:0*) echo ran > '%s'\n%s ;;\n"
                    "esac\n"
                    "exit 1\n" % (fixtures, fixtures, marker, encoder_body))
        os.chmod(fake, 0o755)
        with open(os.path.join(work, "data", "config.ini"), "w") as f:
            f.write("record.ffmpeg=%s\n" % fake)
        cmd = [app, "--headless", "--frames", "100000000", "--data-dir", os.path.join(work, "data"),
               "--record", os.path.join(work, "out.mp4"), rom]
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        t0 = time.time()
        while not os.path.exists(marker):
            if p.poll() is not None:
                out, err = p.communicate()
                fail("%s: the app ended before the encoder was started (exit %s)\n%s%s" %
                     (name, p.returncode, out.decode("utf-8", "replace"), err.decode("utf-8", "replace")))
            if time.time() - t0 > APP_START_TIMEOUT:
                p.kill()
                fail("%s: the encoder was never started" % name)
            time.sleep(0.05)
        time.sleep(1.0)   # frames run; the failing fake has long since gone
        p.send_signal(signal.SIGTERM)
        try:
            out, err = p.communicate(timeout=QUIT_TIMEOUT)
        except subprocess.TimeoutExpired:
            p.kill()
            fail("%s: the app did not end within %d s of SIGTERM" % (name, QUIT_TIMEOUT))
        out = out.decode("utf-8", "replace")
        err = err.decode("utf-8", "replace")
        if "headless: quit requested" not in out:
            fail("%s: the run did not end by the quit request\n%s%s" % (name, out, err))
        if p.returncode != want_rc:
            fail("%s: exit status %s, expected %d\n%s%s" % (name, p.returncode, want_rc, out, err))
        if want_text not in out + err:
            fail("%s: no '%s' line\n%s%s" % (name, want_text, out, err))
        print("ok %s: exit %d" % (name, want_rc))
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main():
    if os.name != "posix":
        print("SKIP: the fake ffmpeg is a shell script")
        return 77
    app, rom = sys.argv[1], sys.argv[2]
    fixtures = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures", "record")
    run_case(app, rom, fixtures, "dies", "exit 3", 1, "record: FAIL")
    run_case(app, rom, fixtures, "fine", "cat >/dev/null; exit 0", 0, "record: OK")
    print("PASS record_quit_status")
    return 0


if __name__ == "__main__":
    sys.exit(main())
