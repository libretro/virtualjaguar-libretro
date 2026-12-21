# Publishing direct app updates

The regular ZIPs, Homebrew cask, WinGet packages and shell installer retain
their own update paths. Only the separate [macOS](../app/packaging/macos/SPARKLE.md)
and [Windows](../app/packaging/windows/UPDATES.md) builds consume these feeds.

## Signing boundary

Set VJ_UPDATE_REPOSITORY to Provenance-Emu/virtualjaguar-updates. Keep
VJ_SPARKLE_STABLE_KEY, VJ_SPARKLE_NIGHTLY_KEY, VJ_WINSPARKLE_STABLE_KEY
and VJ_WINSPARKLE_NIGHTLY_KEY identical in both repositories. These are
public keys. Only the updates repository holds the matching PKCS#8 PEM
secrets (replace _KEY with _PEM) in its main-only direct-updates environment.
Protect main against non-admin writes and keep release immutability enabled
there. The two repositories each use their own built-in Actions token.

## Publishing

After qualifying native upgrades, set VJ_DIRECT_UPDATES_ENABLED=true here.
A successful rolling nightly or stable release on a push builds the Developer
ID signed and notarized Mac ZIP and Azure signed Windows installers. The
direct-ready artifact marks the run eligible only after both signing jobs
succeed. The [protected publisher](https://github.com/Provenance-Emu/virtualjaguar-updates/actions/workflows/publish.yml)
checks the current public tags and Release push runs every ten minutes.
It signs the final bytes, releases immutable assets, verifies the downloads
on native runners and commits all three feeds and the source run ID together
on feeds. This repository waits for that receipt, dispatches Pages, checks
the live XML byte for byte and adds the download links to the release.

## Recovery

Inspect the protected publisher run first. Dispatch it on main to retry
the current releases with the original artifacts. A retry with different
bytes for an existing tag fails. Never delete or move immutable tags.
Retry the source feeds job if Pages or the wait timed out. The manual
Verify direct update feeds workflow checks existing detached signatures
and uploads candidate XML for inspection without publishing.
