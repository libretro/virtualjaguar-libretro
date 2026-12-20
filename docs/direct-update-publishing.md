# Publishing direct app updates

The Homebrew cask and WinGet manifest keep using the existing macOS ZIP and
Windows installers. The dedicated update repository only carries the separate
Sparkle and WinSparkle packages. See the
[macOS](../app/packaging/macos/SPARKLE.md) and
[Windows](../app/packaging/windows/UPDATES.md) packaging instructions.

## Provisioning

Set `VJ_UPDATE_REPOSITORY` to `Provenance-Emu/virtualjaguar-updates` with
release immutability enabled. Initialize a `feeds` branch. Configure the
repository variables `VJ_SPARKLE_STABLE_KEY`, `VJ_SPARKLE_NIGHTLY_KEY`,
`VJ_WINSPARKLE_STABLE_KEY`, and `VJ_WINSPARKLE_NIGHTLY_KEY` with the public keys
used by the direct builds. Keep private signing keys in the trusted signing
environment. The `direct-updates` GitHub environment needs a
`VJ_UPDATE_FEED_TOKEN` scoped to writing contents in the dedicated repository.

Store the four corresponding Ed25519 private keys as unencrypted PKCS#8
PEM secrets in that environment. Replace the public variable suffix
`_KEY` with `_PEM` for the secret name. Restrict deployment to develop
and release tags. The environment token needs Contents write on the
update repository. After the feeds advance, the publish job dispatches
`pages.yml` on `develop` in `libretro/virtualjaguar-libretro` with the
built-in workflow token. Both reusable workflow callers pass through
Actions write for this dispatch. A retry also dispatches when the feeds
are already committed. The six-hour schedule alone can exceed the
90-minute verification window. The generator fetches the public feeds
branch directly with `--releases-from-github`.

## Automatic publishing

After qualifying native upgrades, set the repository variable
`VJ_DIRECT_UPDATES_ENABLED=true`. A successful Release workflow on
develop or a version tag calls `direct-updates.yml`. It builds the
universal macOS app and both Windows installers, requires notarization
and Azure signing, then publishes immutable downloads. The publisher
downloads and verifies each public asset before advancing all three
feeds together. Pages takes the XML files from the feeds branch.
The workflow waits up to 90 minutes for the public XML to match the
validated feeds before adding download links to the release notes.

Retry failed jobs in the original run to reuse the signed artifacts.
A retry with different bytes for an already published tag fails.
Use the manual feed workflow below to recover an interrupted publication
with the original detached signatures.

## Manual publication and recovery

1. Stage the separate direct packages, apply Developer ID and notarization
   or Authenticode, and sign the final distributable bytes with the appropriate
   updater key. Use the same Release workflow run number for both nightly
   platforms and both Windows architectures.
2. Qualify the signed upgrade and save preservation on the supported
   architectures. Publish the immutable releases using the asset names and tags
   in the platform packaging instructions.
3. Dispatch **Publish direct update feeds** on `develop` with the three detached
   signatures and the release version or nightly build number. Leave **publish**
   off to verify the public artifacts and inspect the candidate XML.
4. Dispatch with **publish** on once the candidates have been reviewed. The
   publication step checks the current branch for stale builds, writes all
   three feeds in one commit, and uses a non-force push. A concurrent change
   causes the push to fail. An exact replay is a no-op.
5. Run the site publisher and verify all three feed URLs from the public site.
