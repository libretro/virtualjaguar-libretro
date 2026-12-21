"""Render published posts from the portfolio into the Virtual Jaguar news page."""
import datetime
from email.utils import format_datetime
import xml.etree.ElementTree as ET
import html
from html.parser import HTMLParser
import json
import os
import re
from urllib.parse import urljoin, urlsplit
from urllib.request import Request, urlopen

BLOG = "https://joemattiello.dev/blog/"
# Read the deployed artifact directly. The custom domain rejects urllib requests.
HISTORY = ("https://api.github.com/repos/JoeMatt/joematt.github.io/commits"
           "?sha=gh-pages&path=blog/jaguar.json&per_page=1")
FEED = "https://raw.githubusercontent.com/JoeMatt/joematt.github.io/{}/blog/jaguar.json"
TAGS = set("a p ul ol li strong em code pre blockquote h2 h3 h4 table thead tbody tr th td div br".split())


class Article(HTMLParser):
    """Rebuild a small HTML vocabulary. Never copy attributes from the feed."""
    def __init__(self, url):
        super().__init__()
        self.url = url
        self.parts = []
        self.stack = []

    def handle_starttag(self, tag, attrs):
        if tag not in TAGS:
            raise ValueError("Unexpected blog element: " + tag)
        if tag == "br":
            self.parts.append("<br>")
            return
        extra = ""
        if tag == "a":
            href = urljoin(self.url, dict(attrs)["href"])
            if urlsplit(href).scheme != "https" or not urlsplit(href).hostname:
                raise ValueError("Expected an HTTPS article link")
            extra = ' href="%s"' % html.escape(href, quote=True)
        self.parts.append("<%s%s>" % (tag, extra))
        self.stack.append(tag)

    def handle_startendtag(self, tag, attrs):
        if tag == "br":
            self.handle_starttag(tag, attrs)
        else:
            super().handle_startendtag(tag, attrs)

    def handle_endtag(self, tag):
        if not self.stack or self.stack.pop() != tag:
            raise ValueError("Mismatched article tag: " + tag)
        self.parts.append("</%s>" % tag)

    def handle_data(self, data):
        self.parts.append(html.escape(data, quote=False))


def stories(body, posts):
    """Collect local news and sanitized blog copies in publication order."""
    intro, marker, local = body.partition('<article class="win"')
    if not marker or not posts:
        raise ValueError("Missing local news or empty Jaguar feed")
    entries = {}
    for number, item in enumerate(local.split(marker), 1):
        label = f"local story #{number}"

        def field(pattern, name):
            match = re.search(pattern, item, re.S)
            if not match or not match[1].strip():
                raise ValueError(f"Missing or invalid {name} in {label}")
            return match[1].strip()

        slug = field(r'^[^>]*?\sid="([a-z0-9-]+)"', "id")
        label += " (" + slug + ")"
        if slug in entries:
            raise ValueError("Duplicate " + label)
        date = field(r'<time datetime="([0-9-]+)"', "date")
        try:
            date = datetime.date.fromisoformat(date).isoformat()
        except ValueError as exc:
            raise ValueError("Invalid date in " + label) from exc
        title = " ".join(html.unescape(field(r'<h2>(.*?)</h2>', "heading")).split())
        content = field(r'<div class="win-body">(.*)</div>\s*</article>', "body")
        entries[slug] = (date, title, content, None)
    for post in posts:
        slug = post["slug"]
        if not re.fullmatch(r"[a-z0-9-]+", slug) or slug in entries:
            raise ValueError("Invalid or duplicate blog slug")
        url = BLOG + slug + "/"
        date = datetime.date.fromisoformat(post["date"]).isoformat()
        article = Article(url)
        article.feed(post["body"])
        article.close()
        if article.stack or not article.parts or not post["title"].strip():
            raise ValueError("Incomplete article: " + slug)
        content = (f'<p><time datetime="{date}">{date}</time> &middot; Joe Mattiello &middot; '
                   f'<a href="{url}">Original post on joemattiello.dev</a></p>\n'
                   + ''.join(article.parts))
        entries[slug] = (date, post["title"], content, url)
    return intro, sorted(entries.items(), key=lambda pair: pair[1][0], reverse=True)


def render(body, posts, site_base):
    intro, entries = stories(body, posts)
    cards = [intro]
    pages = {}
    channel = ET.Element("channel")
    ET.SubElement(channel, "title").text = "Virtual Jaguar News"
    ET.SubElement(channel, "link").text = site_base + "news.html"
    ET.SubElement(channel, "description").text = "Virtual Jaguar development and releases"
    for slug, (date, title, content, source) in entries:
        name = f"news/{slug}.html"
        headline = html.escape(title)
        text = html.unescape(re.sub(r"<[^>]+>", " ", content.split("</p>", 1)[-1]))
        summary = " ".join(text.split())
        if len(summary) > 175:
            summary = summary[:175].rsplit(" ", 1)[0] + "..."
        cards.append(f'<article class="win" id="{slug}">\n'
                     f'  <h2><a href="{name}">{headline}</a></h2>\n'
                     f'  <div class="win-body"><time datetime="{date}">{date}</time>'
                     f'<p>{html.escape(summary)}</p></div>\n</article>')
        meta = dict(nav="News", title=title + " | Virtual Jaguar",
                    description=summary or title, headline=title, date=date, source=source)
        pages[name] = (meta, f'<article class="news-story"><a href="news.html#{slug}">All news</a>'
                       f'<h1>{headline}</h1>{content}</article>')
        item = ET.SubElement(channel, "item")
        ET.SubElement(item, "title").text = title
        ET.SubElement(item, "description").text = summary or title
        ET.SubElement(item, "link").text = site_base + name
        ET.SubElement(item, "guid").text = site_base + name
        day = datetime.datetime.fromisoformat(date).replace(tzinfo=datetime.timezone.utc)
        ET.SubElement(item, "pubDate").text = format_datetime(day, usegmt=True)
    rss = ET.Element("rss", version="2.0")
    rss.append(channel)
    return "\n".join(cards), pages, ET.tostring(rss, encoding="utf-8", xml_declaration=True)


def load(snapshot, live):
    if live:
        # Pin the content to the commit used for lastmod, including edits
        # to older posts that retain their original publication dates.
        request = Request(HISTORY)
        token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN")
        if token:
            # Hosted runners share anonymous limits. Authenticate only the API
            # request, never a redirect or the public raw feed download.
            request.add_unredirected_header("Authorization", "Bearer " + token)
        with urlopen(request, timeout=20) as history:
            commit = json.load(history)[0]
        sha = commit["sha"]
        if not re.fullmatch("[0-9a-f]{40}", sha):
            raise ValueError("Invalid feed revision")
        day = datetime.date.fromisoformat(commit["commit"]["committer"]["date"][:10])
        with urlopen(FEED.format(sha), timeout=20) as response:
            data = response.read(4 * 1024 * 1024 + 1)
            if len(data) > 4 * 1024 * 1024:
                raise ValueError("Jaguar feed exceeds 4 MiB")
            return json.loads(data), day.isoformat()
    return json.loads(snapshot.read_text(encoding="utf-8")), ""
