import unittest
from unittest.mock import patch
import indexnow as ix


class Notifications(unittest.TestCase):
    def test_proof_key(self):
        self.assertRegex(ix.KEY, r"^[0-9a-f]{32}$")

    @patch("indexnow.time.sleep")
    @patch("indexnow.snapshot")
    def test_retry(self, snapshot, sleep):
        snapshot.side_effect = [TimeoutError(), {"a": 1}, {"a": 2}, {"a": 3}, {"a": 3}]
        self.assertEqual(ix.retry(ix.stable_snapshot), {"a": 3})
        self.assertEqual(sleep.call_count, 2)
        snapshot.side_effect = ix.HTTPError(ix.BASE, 403, "Forbidden", {}, None)
        with self.assertRaises(ix.HTTPError):
            ix.retry(ix.stable_snapshot)
        self.assertEqual(sleep.call_count, 2)

    def test_delta(self):
        prior = {ix.BASE: "a", ix.BASE + "old.html": "b", "https://other.com/": "c"}
        current = {ix.BASE: "a", ix.BASE + "new.html": "d"}
        self.assertEqual(ix.changes(prior, current), [ix.BASE + "new.html", ix.BASE + "old.html"])
        self.assertEqual(ix.changes(current, current), [])
        self.assertEqual(ix.changes({ix.BASE: "b"}, {ix.BASE: "c"}), [ix.BASE])

    @patch("indexnow.read")
    def test_public_pages(self, read):
        sitemap = f'<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9"><url><loc>{ix.BASE}</loc></url></urlset>'
        opening = '<!DOCTYPE html>\n<html lang="en">\n'
        link = f'<link href="{ix.BASE}" rel="canonical">'
        read.side_effect = [ix.KEY.encode(), sitemap.encode(), f"{opening}<head>\n{link}</head>".encode()]
        self.assertEqual(list(ix.snapshot()), [ix.BASE])
        for stale in ["stale", f"<div>text</div><head>{link}</head>", f"<head><!--{link}--></head>", f"<body>{link}</body>",
                      f"<head>{link}{link}</head>", f"<body><head>{link}</head></body>",
                      f"<head></head><head>{link}</head>"]:
            read.side_effect = [ix.KEY.encode(), sitemap.encode(), (opening + stale.replace("<head>", "<head>\n")).encode()]
            with self.assertRaises(ValueError):
                ix.snapshot()


if __name__ == "__main__":
    unittest.main()
