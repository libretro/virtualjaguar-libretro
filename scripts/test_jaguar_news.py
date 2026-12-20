import os
import unittest
from unittest.mock import patch
from pathlib import Path

import jaguar_news as news


class NewsTest(unittest.TestCase):
    def setUp(self):
        self.local = '<article class="win"><time datetime="2026-01-01"></time></article>'
        self.item = dict(slug="one", title="A & B", date="2026-01-02",
                         body='<p onclick="x"><a href="/blog/">Blog</a></p>')

    def test_placement_links_and_escaping(self):
        result, day = news.render(self.local, [self.item, dict(self.item, slug="two", date="2025-12-31")])
        self.assertLess(result.index('id="one"'), result.index(self.local))
        self.assertLess(result.index(self.local), result.index('id="two"'))
        self.assertEqual(day, "2026-01-02")
        self.assertIn('A &amp; B', result)
        self.assertIn('href="https://joemattiello.dev/blog/"', result)
        self.assertNotIn('onclick', result)

    @patch("jaguar_news.urlopen")
    @patch.dict(os.environ, {"GH_TOKEN": "test-token"})
    def test_live_feed(self, fetch):
        import json
        response = fetch.return_value.__enter__.return_value
        revision = {"sha": "a" * 40, "commit": {"committer": {"date": "2026-02-04T00:00:00Z"}}}
        history = json.dumps([revision]).encode()
        response.read.side_effect = [history, json.dumps([self.item]).encode(),
                                     history, b" " * (4 * 1024 * 1024 + 1)]
        self.assertEqual(news.load(None, True), ([self.item], "2026-02-04"))
        request = fetch.call_args_list[0].args[0]
        self.assertEqual(request.full_url, news.HISTORY)
        self.assertEqual(request.get_header("Authorization"), "Bearer test-token")
        self.assertNotIn("Authorization", request.headers)
        fetch.assert_called_with(news.FEED.format(revision["sha"]), timeout=20)
        with self.assertRaises(ValueError):
            news.load(None, True)

    def test_line_breaks(self):
        for br in ("<br>", "<br/>", "<br />"):
            result, _ = news.render(self.local, [dict(self.item, body=f"<p>a{br}b</p>")])
            self.assertIn("<p>a<br>b</p>", result)

    def test_invalid_input(self):
        for body in ['<script>alert(1)</script>', '<a href="javascript:evil()">x</a>', '<p>missing end']:
            with self.assertRaises(ValueError):
                news.render(self.local, [dict(self.item, body=body)])
        for items in [[], [self.item, self.item], [dict(self.item, slug="../hidden")]]:
            with self.assertRaises(ValueError):
                news.render(self.local, items)

    def test_backfill(self):
        site = Path(__file__).resolve().parents[1] / 'site'
        result, _ = news.render((site / 'pages/news.html').read_text(), news.load(site / 'jaguar.json', False)[0])
        self.assertEqual(result.count('Original post on joemattiello.dev'), 8)
        self.assertIn('v3-15-0-measured-dram-timing', result)
        self.assertNotIn('about-author', result)


if __name__ == '__main__':
    unittest.main()
