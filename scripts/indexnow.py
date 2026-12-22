"""Notify IndexNow of live Virtual Jaguar sitemap changes after deployment."""
import hashlib
from html.parser import HTMLParser
import json
from pathlib import Path
import re
import time
from urllib.error import HTTPError, URLError
import xml.etree.ElementTree as ET
from urllib.parse import urlsplit
from urllib.request import Request, urlopen

BASE = "https://virtualjaguar.org/"
KEY = "e59d43ae623b8ef610497fafb51389d9"  # Public IndexNow proof file.
STATE = Path(".indexnow/pages.json")


def read(url):
    # Cloudflare rejects the default Python-urllib agent on the public site.
    request = Request(url, headers={"User-Agent": f"VirtualJaguar-SitePublishCheck/1.0 (+{BASE})"})
    with urlopen(request, timeout=20) as response:
        if response.url != url:
            raise ValueError("Unexpected redirect for " + url)
        return response.read()


class Canonicals(HTMLParser):
    def __init__(self):
        super().__init__()
        self.in_head = False
        self.urls = []
        self.head_finished = False

    def handle_starttag(self, tag, attrs):
        if not self.head_finished and tag not in ("html", "head", "meta", "title", "base", "link", "script", "style"):
            raise ValueError("Unexpected content before end of head")
        if tag == "head":
            if self.in_head or self.head_finished:
                raise ValueError("Unexpected second or misplaced head")
            self.in_head = True
        if tag == "body":
            self.in_head = False
            self.head_finished = True
        if self.in_head and tag == "link":
            fields = dict(attrs)
            if "canonical" in (fields.get("rel") or "").lower().split():
                self.urls.append(fields.get("href"))

    def handle_endtag(self, tag):
        if tag == "head":
            self.in_head = False
            self.head_finished = True


def page_digest(content):
    # Cloudflare varies both the script order and request identifiers. Only
    # normalize injected scripts for comparison, after validating the raw HTML.
    content = re.sub(
        rb'<script(?:>window\.__CF\$cv\$params=|[^>]* src="https://static\.cloudflareinsights\.com/beacon\.min\.js[^"]*"[^>]*>)'
        rb'.*?</script>\n?', b'', content, flags=re.DOTALL)
    return hashlib.sha256(content).hexdigest()


def snapshot():
    if read(BASE + KEY + ".txt").decode().strip() != KEY:
        raise ValueError("Public IndexNow proof does not match")
    root = ET.fromstring(read(BASE + "sitemap.xml"))
    urls = [node.text for node in root.findall("{*}url/{*}loc")]
    if BASE not in urls or len(urls) != len(set(urls)):
        raise ValueError("Invalid sitemap")
    current = {}
    for url in urls:
        if not re.fullmatch(re.escape(BASE) + r"(?:(?:news/)?[a-z0-9-]+\.html)?", url):
            raise ValueError("Unexpected sitemap URL")
        content = read(url)
        # Require the exact opening structure emitted by build_site.layout.
        if not content.startswith(b'<!DOCTYPE html>\n<html lang="en">\n<head>\n'):
            raise ValueError("Unexpected document opening for " + url)
        parser = Canonicals()
        parser.feed(content.decode("utf-8"))
        parser.close()
        if not parser.head_finished or parser.urls != [url]:
            raise ValueError("Unexpected canonical URL for " + url)
        current[url] = page_digest(content)
    return current


def changes(previous, current):
    # IndexNow also accepts deleted pages from the previous verified snapshot.
    return sorted(url for url in previous.keys() | current.keys()
                  if previous.get(url) != current.get(url) and url.startswith(BASE))


def retry(operation):
    for delay in (5, 20, None):
        try:
            return operation()
        except HTTPError as exc:
            if exc.code not in (408, 429, 500, 502, 503, 504) or delay is None:
                raise
        except (URLError, TimeoutError, ConnectionError, InterruptedError):
            if delay is None:
                raise
        time.sleep(delay)


def stable_snapshot():
    current = snapshot()
    if current != snapshot():
        raise InterruptedError("Published pages changed during verification")
    return current


def main():
    current = retry(stable_snapshot)
    previous = json.loads(STATE.read_text()) if STATE.exists() else {}
    urls = changes(previous, current)
    print("Changed URLs:", len(urls))
    if urls:
        body = json.dumps(dict(host=urlsplit(BASE).hostname, key=KEY, urlList=urls)).encode()
        req = Request("https://api.indexnow.org/indexnow", data=body,
                      headers={"Content-Type": "application/json; charset=utf-8"})

        def submit():
            with urlopen(req, timeout=30) as response:
                if response.status not in (200, 202):
                    raise RuntimeError("IndexNow status " + str(response.status))
                print("IndexNow HTTP", response.status)

        retry(submit)
    STATE.parent.mkdir(exist_ok=True)
    STATE.write_text(json.dumps(current, sort_keys=True))


if __name__ == "__main__":
    main()
