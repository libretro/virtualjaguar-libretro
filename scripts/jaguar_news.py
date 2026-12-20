"""Render published posts from the portfolio into the Virtual Jaguar news page."""
import datetime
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


def render(body, posts):
    intro, marker, local = body.partition('<article class="win"')
    if not marker or not posts:
        raise ValueError("Missing local news or empty Jaguar feed")
    entries = []
    for item in local.split(marker):
        day = re.search(r'<time datetime="([0-9-]+)"', item)[1]
        entries.append((datetime.date.fromisoformat(day).isoformat(), marker + item))
    seen = set()
    for post in posts:
        slug = post["slug"]
        if not re.fullmatch(r"[a-z0-9-]+", slug) or slug in seen:
            raise ValueError("Invalid or duplicate blog slug")
        seen.add(slug)
        url = BLOG + slug + "/"
        date = datetime.date.fromisoformat(post["date"]).isoformat()
        title = html.escape(post["title"])
        article = Article(url)
        article.feed(post["body"])
        article.close()
        if article.stack or not article.parts or not title:
            raise ValueError("Incomplete article: " + slug)
        entries.append((date, f'''<article class="win" id="{slug}">
  <h2><a href="#{slug}">{title}</a></h2>
  <div class="win-body">
    <p><time datetime="{date}">{date}</time> &middot; Joe Mattiello &middot;
       <a href="{url}">Original post on joemattiello.dev</a></p>
    <details class="fold"><summary>Read article</summary>
      {''.join(article.parts)}
    </details>
  </div>
</article>'''))
    entries.sort(key=lambda e: e[0], reverse=True)
    return intro + "\n\n".join(entry for _, entry in entries), entries[0][0]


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
