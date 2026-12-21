import os
import xml.etree.ElementTree as ET
import unittest
from unittest.mock import patch
from pathlib import Path

import jaguar_news as news


class NewsTest(unittest.TestCase):
    def setUp(self):
        self.local = ('<article class="win" id="local"><h2>Local</h2><div class="win-body">'
                      '<p><time datetime="2026-01-01"></time></p><p>Local story</p></div></article>')
        self.base = "https://example.com/project/"
        self.item = dict(slug="one", title="A & B", date="2026-01-02",
                         body='<p onclick="x"><a href="/blog/">Blog</a></p>')

    def test_placement_links_and_escaping(self):
        result, pages, rss = news.render(self.local, [self.item, dict(self.item, slug="two", date="2025-12-31")], self.base)
        self.assertLess(result.index('id="one"'), result.index('id="local"'))
        self.assertLess(result.index('id="local"'), result.index('id="two"'))
        self.assertEqual(ET.fromstring(rss).findtext("channel/item/link"), self.base + "news/one.html")
        self.assertIn('href="news/one.html"', result)
        result = pages["news/one.html"][1]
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
            _, pages, _ = news.render(self.local, [dict(self.item, body=f"<p>a{br}b</p>")], self.base)
            result = pages["news/one.html"][1]
            self.assertIn("<p>a<br>b</p>", result)

    def test_local_fields(self):
        for field in ['id="local"', 'datetime', '<h2>', 'win-body', '2026-01-01']:
            with self.assertRaisesRegex(ValueError, "local story #1"):
                news.stories(self.local.replace(field, ""), [self.item])
        local = self.local.replace(' id=', ' lang="en" id=').replace('Local', 'Two\nlines')
        _, pages, _ = news.render(local, [self.item], self.base)
        self.assertEqual(pages["news/local.html"][0]["title"], "Two lines | Virtual Jaguar")

    def test_invalid_input(self):
        for body in ['<script>alert(1)</script>', '<a href="javascript:evil()">x</a>', '<p>missing end']:
            with self.assertRaises(ValueError):
                news.render(self.local, [dict(self.item, body=body)], self.base)
        for items in [[], [dict(self.item, slug="local")], [self.item, self.item], [dict(self.item, slug="../hidden")]]:
            with self.assertRaises(ValueError):
                news.render(self.local, items, self.base)

    def test_backfill(self):
        site = Path(__file__).resolve().parents[1] / 'site'
        index, pages, _ = news.render((site / 'pages/news.html').read_text(), news.load(site / 'jaguar.json', False)[0], self.base)
        self.assertEqual(len(pages), 9)
        result = ''.join(body for _, body in pages.values())
        self.assertEqual(result.count('Original post on joemattiello.dev'), 8)
        self.assertIn('v3-15-0-measured-dram-timing', index)
        self.assertNotIn('about-author', result)


if __name__ == '__main__':
    unittest.main()
