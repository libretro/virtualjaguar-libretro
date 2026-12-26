#!/usr/bin/env python3
"""Unit tests for the nightly handling in build_site.py.

The rolling nightly release can be missing: before the first publish on a new
tag, or after the release was removed (both happened on 2026-12-07).  The
GitHub API then answers 404 for it.  The site must still build, keep the
stable downloads, and not send anyone to the nightly release page, which is a
404 too.  Stdlib only; the API is mocked and the full builds read the
committed fixture.
"""
import io
import json
import subprocess
import sys
import tempfile
import unittest
import urllib.error
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import build_site as bs  # noqa: E402

FIXTURE = HERE / "testdata" / "releases.json"


def fixture():
    return json.loads(FIXTURE.read_text(encoding="utf-8"))


class UpdateFeeds(unittest.TestCase):
    def test_channels_are_published_as_complete_sets(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "feeds"
            out = Path(tmp) / "site"
            bs.copy_update_feeds(source, out)
            self.assertFalse(out.exists())
            for channel in ("nightly", "stable"):
                paths = (f"macos/{channel}/appcast.xml",
                         f"windows/{channel}-arm64.xml", f"windows/{channel}-x64.xml")
                for path in paths:
                    file = source / path
                    file.parent.mkdir(parents=True, exist_ok=True)
                    file.write_text(path)
                bs.copy_update_feeds(source, out)
                for path in paths:
                    self.assertEqual((out / "updates" / path).read_text(), path)
            file.unlink()
            with mock.patch("sys.stderr", io.StringIO()), self.assertRaises(SystemExit):
                bs.copy_update_feeds(source, out)
            file.symlink_to(source / paths[0])
            with mock.patch("sys.stderr", io.StringIO()), self.assertRaises(SystemExit):
                bs.copy_update_feeds(source, out)


class FakeResponse(io.BytesIO):
    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False


def fake_api(nightly_status):
    """urlopen for fetch_releases: the fixture's releases, and for the nightly
    the release (200) or an HTTP error with that status.  A list of statuses
    is answered one per request, the last one repeated."""
    data = fixture()
    answers = list(nightly_status) if isinstance(nightly_status, list) \
        else [nightly_status]

    def urlopen(req, timeout=None):
        url = req.full_url
        if url.endswith("/releases/latest"):
            body = data["latest"]
        elif url.endswith("/releases/tags/" + bs.NIGHTLY_TAG):
            status = answers.pop(0) if len(answers) > 1 else answers[0]
            if status != 200:
                raise urllib.error.HTTPError(url, status, "status",
                                             None, None)
            body = data["nightly"]
        elif "/releases?per_page=" in url:
            body = [data["latest"]] + data["older"]
        else:
            raise AssertionError("unexpected request: %s" % url)
        return FakeResponse(json.dumps(body).encode("utf-8"))
    return urlopen


class FetchReleases(unittest.TestCase):
    def fetch(self, nightly_status):
        # No real waiting: record the retry delays instead.
        self.slept = []
        with mock.patch("urllib.request.urlopen", fake_api(nightly_status)), \
                mock.patch("time.sleep", self.slept.append), \
                mock.patch("sys.stderr", io.StringIO()):
            return bs.fetch_releases()

    def test_nightly_404_is_absent_and_stable_stays(self):
        out = self.fetch(404)
        self.assertIsNone(out["nightly"])
        # ... but only after asking again through every retry delay.
        self.assertEqual(self.slept, list(bs.NIGHTLY_404_RETRY_DELAYS))
        self.assertEqual(out["latest"]["tag_name"],
                         fixture()["latest"]["tag_name"])
        self.assertTrue(out["latest"]["assets"])
        self.assertTrue(out["older"])
        self.assertTrue(bs.nightly_absent(out))

    def test_nightly_present(self):
        out = self.fetch(200)
        self.assertEqual(out["nightly"]["tag_name"], bs.NIGHTLY_TAG)
        self.assertFalse(bs.nightly_absent(out))
        self.assertEqual(self.slept, [])

    def test_nightly_404_during_a_publish_is_asked_again(self):
        # A nightly publish makes the release a draft for one round-trip,
        # which a read-only token sees as 404: that moment must not publish a
        # site without the nightly.
        out = self.fetch([404, 200])
        self.assertEqual(out["nightly"]["tag_name"], bs.NIGHTLY_TAG)
        self.assertFalse(bs.nightly_absent(out))
        self.assertEqual(self.slept, list(bs.NIGHTLY_404_RETRY_DELAYS[:1]))

    def test_other_failure_after_a_404_is_fatal(self):
        with self.assertRaises(SystemExit):
            self.fetch([404, 502])

    def test_any_other_nightly_failure_is_fatal(self):
        # Only "does not exist" may publish a page without the nightly: a
        # server error or a rate limit must keep the previous deployment.
        for status in (403, 500, 502):
            with self.subTest(status=status):
                with self.assertRaises(SystemExit):
                    self.fetch(status)
                self.assertEqual(self.slept, [], "only a 404 is asked again")

    def test_missing_latest_is_fatal(self):
        def urlopen(req, timeout=None):
            raise urllib.error.HTTPError(req.full_url, 404, "Not Found",
                                         None, None)
        with mock.patch("urllib.request.urlopen", urlopen), \
                mock.patch("sys.stderr", io.StringIO()):
            with self.assertRaises(SystemExit):
                bs.fetch_releases()


class NightlyAbsent(unittest.TestCase):
    def test_states(self):
        data = fixture()
        self.assertFalse(bs.nightly_absent(data))
        self.assertFalse(bs.nightly_absent(None), "offline build: unknown")
        data.pop("nightly")
        self.assertTrue(bs.nightly_absent(data))
        data["nightly"] = None
        self.assertTrue(bs.nightly_absent(data))


class NightlyBlocks(unittest.TestCase):
    TEXT = ("a\n"
            "  <!-- nightly -->\n  <p>get it</p>\n  <!-- /nightly -->\n"
            "  <!-- no-nightly -->\n  <p>none</p>\n  <!-- /no-nightly -->\n"
            "b\n")

    def test_published(self):
        self.assertEqual(bs.nightly_blocks(self.TEXT, False),
                         "a\n  <p>get it</p>\nb\n")

    def test_absent(self):
        self.assertEqual(bs.nightly_blocks(self.TEXT, True),
                         "a\n  <p>none</p>\nb\n")

    def test_unbalanced_marker_is_fatal(self):
        with mock.patch("sys.stderr", io.StringIO()):
            with self.assertRaises(SystemExit):
                bs.nightly_blocks("<!-- nightly -->\n<p>x</p>\n", False)


class RenderDownloads(unittest.TestCase):
    def test_absent_nightly_is_not_advertised(self):
        data = fixture()
        data.pop("nightly")
        stable = data["latest"]["assets"][0]["browser_download_url"]
        for app_only in (False, True):
            with self.subTest(app_only=app_only):
                page = bs.render_downloads(data, app_only=app_only)
                self.assertNotIn(bs.NIGHTLY_URL, page)
                self.assertNotIn(bs.NIGHTLY_TAG, page)
                self.assertNotIn('data-rel="nightly"', page)
                self.assertIn('data-kind="latest"', page)
        self.assertIn(stable, bs.render_downloads(data))

    def test_published_nightly_is_offered(self):
        page = bs.render_downloads(fixture())
        self.assertIn('data-rel="nightly" data-kind="nightly"', page)
        self.assertIn(bs.NIGHTLY_URL, page)

    def test_offline_build_keeps_the_release_page_link(self):
        # No release data at all: nothing is known to be missing.
        self.assertIn(bs.NIGHTLY_URL, bs.render_downloads(None))
        self.assertIn(bs.NIGHTLY_URL, bs.render_downloads(None, app_only=True))


class FullBuild(unittest.TestCase):
    """The whole site, as pages.yml builds it from the fixture."""

    def run_script(self, *args):
        """Run a site script quietly; on failure, fail the test with what the
        script printed (the layout, link or asset diagnostic), not only its
        exit status."""
        cmd = [sys.executable] + [str(a) for a in args]
        p = subprocess.run(cmd, capture_output=True, text=True)
        if p.returncode != 0:
            self.fail("%s exited %d\n--- stdout ---\n%s\n--- stderr ---\n%s"
                      % (" ".join(cmd), p.returncode, p.stdout, p.stderr))

    def build(self, releases):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        out = Path(tmp.name) / "site"
        rel = Path(tmp.name) / "releases.json"
        rel.write_text(json.dumps(releases), encoding="utf-8")
        self.run_script(HERE / "build_site.py", "--out", out, "--releases", rel)
        self.run_script(HERE / "check_site.py", out)
        self.run_script(HERE / "check_downloads.py", out, rel)
        return dict((p.name, p.read_text(encoding="utf-8"))
                    for p in out.glob("*.html"))

    def test_a_failing_script_reports_its_output(self):
        with self.assertRaises(AssertionError) as cm:
            self.run_script("-c", "import sys; print('to stdout'); "
                                  "sys.exit('to stderr')")
        self.assertIn("exited 1", str(cm.exception))
        self.assertIn("to stdout", str(cm.exception))
        self.assertIn("to stderr", str(cm.exception))

    def test_without_a_nightly(self):
        data = fixture()
        data.pop("nightly")
        pages = self.build(data)
        for name, text in pages.items():
            with self.subTest(page=name):
                # Historical posts can name the tag even without a live build.
                self.assertNotIn(bs.NIGHTLY_TAG, text.replace(
                    "<code>" + bs.NIGHTLY_TAG + "</code>", ""))
                self.assertNotRegex(text, r"/releases/(?:tag|download)/nightly(?![\w.-])")
                self.assertNotIn("<!-- nightly", text)
                self.assertNotIn("<!-- no-nightly", text)
        stable = data["latest"]["assets"][0]["browser_download_url"]
        self.assertIn(stable, pages["download.html"])
        self.assertIn("No nightly build is published", pages["download.html"])

    def test_with_a_nightly(self):
        pages = self.build(fixture())
        self.assertIn(bs.NIGHTLY_URL, pages["index.html"])
        self.assertIn(bs.NIGHTLY_URL, pages["download.html"])
        self.assertNotIn("published at the moment", pages["download.html"])
        for name, text in pages.items():
            with self.subTest(page=name):
                self.assertNotRegex(text, r"/releases/(?:tag|download)/nightly(?![\w.-])")
                self.assertNotIn("<!-- nightly", text)
                self.assertNotIn("<!-- no-nightly", text)


if __name__ == "__main__":
    unittest.main()
