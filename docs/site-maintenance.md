# Site maintenance

The project website (<https://virtualjaguar.org/>) is a static site
generated from **committed repository data** — no CMS, no external
dependencies, no hand-maintained compatibility tables.

## Where the site is hosted, and why

The site is GitHub Pages on the **libretro/virtualjaguar-libretro repository** with the verified
custom domain `virtualjaguar.org`.

The old address, `jaguar.provenance-emu.com`, redirects to the same path on
`virtualjaguar.org`. Keep that redirect: apps released before the move
(v3.16.0 and earlier) still request the old host for the Sparkle update
feed, box-art thumbnails and the community cheat store.

Scheduled builds run every six hours. GitHub starts them on the default
branch, `master`, but the workflow checks out `develop` for the site content.
This keeps the published site current between releases. The canonical host
comes from `SITE_BASE` in `scripts/build_site.py`, overridable at build time with `VJ_SITE_BASE`.
Every absolute URL the site emits -- canonical, og:url, sitemap loc,
robots -- derives from that single string, so they cannot drift apart.


## How the automation works

- **Sources** live in `site/`:
  - `site/pages/*.html` — page body fragments. Each starts with
    `<!-- title: ... -->`, `<!-- nav: ... -->` and `<!-- description: ... -->`
    comments; the generator wraps them in the shared layout (header, nav,
    footer), builds the whole SEO head from that metadata, and substitutes
    placeholders (`{{REPO}}`, `{{COMPAT_TABLE}}`, `{{DOCS_URL}}`, …).
    All three comments are **required** — a missing one, or a description over
    200 characters, fails the build.
  - `site/style.css` — the one stylesheet (system fonts, light/dark via
    `prefers-color-scheme`, no external assets of any kind).
  - `site/assets/` — images, copied verbatim (the true-color A/B screenshots
    live here). `assets/share/home.png` is the default social share card and
    `assets/share/app.png` is the app page's (`SHARE_DEFAULT` /
    `SHARE_IMAGES` in `build_site.py`); their `og:image:width`/`height` are
    read from each PNG's own IHDR at build time, so they can't drift.
    `assets/icons/` holds the favicon set; `favicon.ico` is also copied to
    the output root, where browsers request it unprompted.
- **Share cards and favicons**: `scripts/make_share_cards.py` composes both
  1200x630 cards from the game captures in `site/assets/home/` and the app
  captures `site/assets/app_*.png`, and renders the favicon set
  (`favicon.svg`, `favicon.ico`, `icon-192/512.png`, an opaque
  `apple-touch-icon.png`) from the app icon
  `app/packaging/icons/virtualjaguar.svg`. Its outputs are committed; the
  build only copies them. It needs Pillow, `rsvg-convert`
  (`brew install librsvg`) and the Impact font (macOS ships it; elsewhere
  pass `--display-font` / `--text-font`), none of which the site build
  needs. Rerun it after changing the app icon or any capture it lists
  (`HOME_SHOTS` / `APP_*` at the top), then commit what it writes. It
  refuses to write a card that is not exactly 1200x630 or is 1 MB or more.
- **Generator**: `scripts/build_site.py` — python3 **stdlib only** (no pip).
  It renders everything into `_site/` (gitignored).
- **Output check**: `scripts/check_site.py _site` — also stdlib only. The
  generator fails on bad *input*; this fails on bad *output* and runs in CI
  between the build and the deploy, so nothing publishes if it trips. See
  "SEO and structured data" below for what it enforces.
- **Deploy**: `.github/workflows/pages.yml` runs on every push to `develop`
  that touches `site/**`, `scripts/build_site.py`, `docs/cd-boot-matrix.md`,
  the `Makefile` (it supplies the version to the structured data), or the
  workflow itself (plus manual `workflow_dispatch`). It builds `_site/`
  and publishes via `actions/configure-pages` → `upload-pages-artifact` →
  `deploy-pages`. Pages is configured with `build_type=workflow`.
  The checkout uses `fetch-depth: 0` **on purpose** — see "sitemap" below.

### Placeholders available in a page fragment

| Placeholder | Expands to |
|---|---|
| `{{REPO}}` | the GitHub repository URL |
| `{{CORE_VERSION}}` | `CORE_BASE_VERSION` from the `Makefile`, without the `v` |
| `{{DOCS_URL}}` | official libretro docs page for this core |
| `{{DOCS_OPTIONS_URL}}` / `{{DOCS_CONTROLS_URL}}` | its core-options / controllers anchors |
| `{{DOCS_SRC_URL}}` | the Markdown source of that page in `libretro/docs` |
| `{{DOCS_COMPAT_URL}}` | libretro's community Jaguar compatibility list |
| `{{COMPAT_TABLE}}`, `{{COMPAT_BUILD_IDS}}`, `{{COMPAT_N_TITLES}}`, `{{COMPAT_N_HLE_GOOD}}`, `{{COMPAT_N_BIOS_GOOD}}` | parsed from `docs/cd-boot-matrix.md` |
| `{{CART_TABLE}}`, `{{CART_BUILD_IDS}}`, `{{CART_N_TITLES}}`, `{{CART_N_HLE_GOOD}}`, `{{CART_N_BIOS_GOOD}}` | parsed from `docs/cart-boot-matrix.md` |
| `{{RELEASE_LOG}}` | the home page's release log, generated from every `docs/RELEASE_NOTES_v*.md` (v3 and later): newest first, five rows visible, the rest folded. A row's summary is the notes file's opening paragraph (the bold tagline under the H1), so write that paragraph for readers and a new release shows up on the site with no page edit. |
| `{{CART_N_HLE_RUN}}`, `{{CART_N_BIOS_RUN}}` | "N of M" cart rows whose stage is `GAME_CODE`, regardless of the headless video verdict |

The home-page hero is `assets/hero_mosaic.webp`: four frames rendered by the
core with `hires_shot` at `internal_resolution=2x`, `true_color=enabled`,
`usefastblitter=disabled`, `pertitle_defaults=disabled`, cropped and tiled 2x2.
The caption on the page must name exactly those settings.

An unresolved `{{PLACEHOLDER}}` fails the build — checked both in the fragment
and in the fully rendered page, so a typo in the template is caught too.

## SEO and structured data

All of this is generated in `scripts/build_site.py`; **never hand-write meta
tags into a page fragment** — that is how tags drift apart page to page.

- Per-page `<title>` and `<meta name="description">` come from the fragment's
  metadata comments. Subpage titles read `Page | Virtual Jaguar`.
- `<link rel="canonical">`, `og:url` and the sitemap `<loc>` are all built from
  `page_url()` so they are byte-identical per page. The home page canonical is
  the directory form (`…/virtualjaguar-libretro/`), subpages are
  `…/virtualjaguar-libretro/<page>.html`.
- **Link the home page as `./`, never `index.html`.** Pages serves it at both
  URLs; the canonical is the directory form, so an internal `index.html` link
  would point crawlers at the duplicate the canonical rejects. `page_href()`
  handles the header and nav; `check_site.py` fails the build if any `href` in
  the output is `index.html`.
- Open Graph + Twitter (`summary_large_image`) tags, with an absolute
  per-page `og:image` (the home card by default, the app card on
  `app.html`) and its own alt text; the home page's JSON-LD `image` is the
  same card.
- Favicon links on every page: `favicon.ico`, the SVG, the 192/512 PNGs and
  `apple-touch-icon`.
- JSON-LD: `SoftwareApplication` on the home page (version pulled from the
  `Makefile`, GPL-3.0, `isAccessibleForFree`, the platform list that
  `release.yml` actually builds) and `BreadcrumbList` on each subpage. Emitted
  via `json.dumps()` of a dict, so it is valid JSON by construction.
  **No `aggregateRating`/`review`** — we have no such data and will not invent
  any.
- **sitemap.xml**: one `<url>` per page. Articles use the publication date because the feed lacks per-story edit dates. For other pages `lastmod` is the newest
  `git log -1 --format=%cs` across the page's fragment, `style.css`,
  `build_site.py`, and (for the compatibility page) `docs/cd-boot-matrix.md`.
  On a **shallow clone** `git log -1 -- <path>` returns the checkout commit for
  every path, which would stamp every page with the same wrong date — the
  generator detects that (`git rev-parse --is-shallow-repository`) and falls
  back to the build date, and `pages.yml` sets `fetch-depth: 0` so CI has the
  real history. Missing git, an old git without `%cs`, or a source tarball all
  degrade to the same fallback; none of them fail the build. Override the
  fallback with `--build-date YYYY-MM-DD` (default: today, UTC — never
  hardcoded in the script).
- **robots.txt** is emitted with an absolute `Sitemap:` line. The site is a
  domain root (`virtualjaguar.org`), so crawlers honour it as the
  host's policy: everything may be crawled.
- **llms.txt / llms-full.txt** ([llmstxt.org](https://llmstxt.org)) are
  generated from the same page fragments: the index lists every page with its
  `description` comment, the full file carries each page's text. Nothing to
  maintain; a new page appears in both.
- **404.html** is what GitHub Pages serves for a missing path. It is rendered
  with the shared layout, carries `noindex`, no canonical or JSON-LD, and a
  `<base href>` of `SITE_BASE` so its relative links work at any depth.
- Semantic rules the generator upholds: `lang="en"`, exactly **one `<h1>` per
  page** (the site title in the header is an `<a>`, not a heading — leave it
  that way), and descriptive `alt` on every image.
- Still zero trackers, zero analytics, zero external assets *at runtime*.
  **The site ships no JavaScript at all.** The only `<script>` on a page is
  `type="application/ld+json"`. `check_site.py` still permits a deferred
  `<script src>` pointing at a local file under `site/assets/js/`, so the
  door is open if a future page genuinely needs behaviour; nothing uses it
  today. Inline non-JSON-LD scripts and external `src` are hard failures.
- The period chrome (bevels, dither, scanlines, the CRT bezel around the
  hero capture) is **pure CSS in `site/style.css`** — gradients and borders,
  no images, no canvas, no WebGL, no requests. Effects that need a runtime
  do not belong here: this is a five-page evidence site, and every byte of
  script is a byte that can fail in front of the reader.
- Historical note: v3.4.0-era builds fetched and compiled third-party
  Canvas UI WebGL components at deploy time (`scripts/fetch_site_fx.py`,
  gated behind `VJ_SITE_FX_FETCH=1`) to drive a VHS/particle hero effect.
  That pipeline was removed with the 1994-chrome redesign. If third-party
  effect code is ever wanted again, it must go back through a deploy-time
  fetch, never vendored into this GPLv3 tree, because the Canvas UI
  Commons Clause forbids redistributing ported components.
- **Copy standard: zero em dashes and zero en dashes**, anywhere the reader
  can see, `<title>` and `title=` tooltips included. Use a hyphen. It is a
  house style (the site is written in a flat 1994-readme register, and that
  register is 7-bit ASCII), and it is fragile, because dashes arrive from
  three directions: prose typed into a fragment, the layout template in
  `build_site.py`, and the *generated* boot matrices. The third is handled
  by `build_site.normalize_dashes()`, applied in both matrix parsers so the
  rule holds however `cart_boot_matrix.sh` writes a note; the `.md` files
  themselves are never hand-edited, since the compatibility page's whole
  claim is that nothing on it was typed by hand. `check_site.py` fails the
  build on any dash that gets through.

`scripts/check_site.py` enforces all of the above against the built output:
one `<h1>`, `lang="en"`, descriptive `alt` on every image, every local
`href`/`src` resolving, no leftover `{{PLACEHOLDER}}`, canonical == `og:url`
== sitemap `<loc>`, the full Open Graph / Twitter set with an absolute image
that actually exists (twitter:image == og:image, the width/height tags match
the PNG, under 1 MB), the icon and apple-touch-icon links, JSON-LD that parses with the expected `@type` and no
fabricated rating data, distinct titles and descriptions, a well-formed
sitemap listing exactly the generated pages, and no tracker or external-asset
reference, plus the zero-em-dash copy standard. Add a check there when you add
a guarantee here.

## Official libretro documentation (link-only, on purpose)

The canonical reference manual for this core is
<https://docs.libretro.com/library/virtual_jaguar/>, generated from
`docs/library/virtual_jaguar.md` in the [`libretro/docs`](https://github.com/libretro/docs)
repository. The site links to it from the footer of every page, from the home
page, from the compatibility page and from the enhancements page, framed as
*their page is the manual, this site is the project showcase*.

We deliberately **link rather than vendor** that Markdown:

- a local `python3 scripts/build_site.py` must never touch the network;
- vendored copies need attribution plus a sync/provenance mechanism, and go
  stale silently between syncs;
- the upstream page is a living document whose canonical home should receive
  the traffic and the corrections.

If it is ever mirrored instead, it must carry attribution and a
"synced from libretro/docs at `<commit>`" provenance line, and the fetch must
be non-fatal and off by default.

Note that the upstream page is maintained separately from this repository and
can lag recent releases (its frontend-feature table is a known example). Don't
"fix" our site to match it — send a PR to `libretro/docs` instead.

## Where the compatibility data comes from

The CD table on the compatibility page is **parsed at build time** from
`docs/cd-boot-matrix.md` (the first table under its `## Results` heading —
later tables in that doc are historical and ignored). The flow is:

```
test/tools/cd_boot_matrix.sh    (run locally against the private disc corpus)
        → docs/cd-boot-matrix.md   (commit the updated Results table)
        → push to develop          (pages.yml rebuilds and redeploys the site)
```

So updating the site's compatibility data is just: re-run the matrix script,
commit the doc, push. Nothing on the site is typed in by hand.

### Parser strictness (deliberate)

`build_site.py` **fails the workflow loudly** — red run, no deploy — if the
matrix format drifts: missing `## Results` heading, changed column header,
wrong cell count in a row, or an unknown `Mode`. Tolerated in-format noise:

- `<!-- build:<rev> -->` stamps inside cells are extracted (shown on the page
  as the corpus revision) and stripped from the rendered output.
- Unknown `Stage` strings don't fail the build; they render honestly in the
  "not yet verified" bucket. `GAME_CODE` renders as verified; `LOAD_FAIL`,
  `HARNESS_HANG`, and `? (pc_escape …)` render as known issues.

If you change the matrix format on purpose, update `EXPECTED_HEADER` /
`classify_stage()` in `scripts/build_site.py` in the same commit.

## Local preview (one command)

```bash
python3 scripts/build_site.py && python3 scripts/check_site.py _site \
  && python3 -m http.server -d _site 8080
```

Then open <http://localhost:8080/>. The build itself takes well under a second,
and neither step touches the network.

## Editing guidelines (honesty guardrails)

These are hard rules, inherited from how the site was built:

- **Every claim links to evidence**: a committed doc, a merged PR, or the
  validation text of an open PR. Open-PR features must be labeled
  "in review"; roadmap items "in design".
- **No invented compatibility rows** — the table only renders what
  `docs/cd-boot-matrix.md` contains. Cartridge highlights must cite release
  notes or `docs/cart-issue-triage.md`.
- **No unverifiable superlatives** ("best", "fastest"). Real numbers with
  sources are the hype.
- **No claims about other emulators.** Describe what this core does, with
  evidence; do not state or imply what any other emulator lacks.
- Screenshots must be real captures produced by the test tooling, presented
  with honest framing (e.g. the true-color difference panel states its 64×
  amplification).

## Jaguar blog articles

The live build reads blog/jaguar.json directly from JoeMatt/joematt.github.io (gh-pages) on each deployment,
including the six-hour schedule. Publish the feed before enabling this import.
A failed fetch or invalid article stops deployment and leaves the previous site up.
Offline builds use site/jaguar.json. Refresh this fixture from the public feed
and update the backfill test when deliberately refreshing the sample.

## Guides and news URLs

Keep setup guides in GUIDES in scripts/build_site.py and link them from
the relevant landing pages. Each local article in site/pages/news.html
needs a stable unique id, heading, byline with an ISO date and win-body.
Blog slugs share this namespace. All stories get a news/<slug>.html
permalink, a self-canonical URL, BlogPosting metadata, and a news.xml
RSS entry. Imported articles credit and link to the original via isBasedOn.
Keep old news.html fragment IDs on the corresponding cards. The generated
base element resolves site links and assets from the parent of news/.

## IndexNow

After a successful Pages run the default branch runs indexnow.yml. It reads the
public key file, sitemap and canonical pages over HTTPS. A cache compares page
hashes with the last accepted submission. On cache loss it submits all sitemap
URLs. Failed submissions leave the previous cache intact. Run Notify IndexNow
on master to retry. Keep scripts/indexnow.py and its public key aligned across
master and develop. Search Console remains separate.
