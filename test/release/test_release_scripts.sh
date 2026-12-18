#!/usr/bin/env bash
#
# Hermetic tests for the release signing tooling (issues #1151 / #1152):
#   scripts/release/stage.sh, sign-sums.sh, verify.sh and
#   app/packaging/linux/verify-appimage.py.
#
#   bash test/release/test_release_scripts.sh
#
# Nothing talks to GitHub (SKIP_ATTEST=1) and no real key is used: minisign
# and GPG keys are generated into a temp dir when the tools exist and those
# tests are skipped when they do not.  The macOS codesign rows run on macOS.
# VJ_TEST_REAL_APPIMAGE=1 (Linux, network) additionally downloads the pinned
# appimagetool and signs a real AppImage, which proves the gpgme passphrase
# path make-appimage.sh relies on.
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
S="$ROOT/scripts/release"; VA="$ROOT/app/packaging/linux/verify-appimage.py"
T=$(mktemp -d 2>/dev/null || mktemp -d -t vjrel); trap 'command rm -rf "$T"' EXIT
PASS=0; FAIL=0
pass() { PASS=$((PASS + 1)); printf '  ok   %s\n' "$1"; }
fail() { FAIL=$((FAIL + 1)); printf '  FAIL %s\n' "$1"; [ -z "${2:-}" ] || printf '%s\n' "$2" | sed 's/^/         | /'; }
check_rc() { if [ "$2" = "$3" ]; then pass "$1"; else fail "$1 (exit $2, wanted $3)" "${4:-}"; fi; }
check_has() { case "$2" in *"$3"*) pass "$1" ;; *) fail "$1 (missing: $3)" "$2" ;; esac; }
check_lacks() { case "$2" in *"$3"*) fail "$1 (unexpected: $3)" "$2" ;; *) pass "$1" ;; esac; }
have() { command -v "$1" >/dev/null 2>&1; }
OS=$(uname -s)
export SKIP_ATTEST=1

# ---- fixtures: a fake artifacts tree --------------------------------------
A="$T/artifacts"; mkdir -p "$A"
mk() { mkdir -p "$A/$1"; head -c "${3:-3000}" /dev/urandom > "$A/$1/$2"; }
mk virtualjaguar_libretro-linux-x86_64 virtualjaguar_libretro-linux-x86_64.so
mk virtualjaguar_libretro-linux-x86_64 virtualjaguar_libretro-linux-x86_64-debug.tar.gz
mk virtualjaguar_libretro-ios-arm64 virtualjaguar_libretro-ios-arm64.dylib
mk virtualjaguar_libretro-windows-x86_64 virtualjaguar_libretro-windows-x86_64.dll
mk app-package-windows-x64 VirtualJaguar-dev-windows-x64-setup.exe
# The app zip holds more PE files than the executable (#1150): the gate scans them all.
mkdir -p "$T/zip/VirtualJaguar/software-opengl"
head -c 3000 /dev/urandom > "$T/zip/VirtualJaguar/virtualjaguar.exe"
head -c 3000 /dev/urandom > "$T/zip/VirtualJaguar/librashader.dll"
head -c 3000 /dev/urandom > "$T/zip/VirtualJaguar/software-opengl/opengl32.dll"
printf 'portable\n' > "$T/zip/VirtualJaguar/portable.txt"
(cd "$T/zip" && zip -qr "$A/app-package-windows-x64/VirtualJaguar-dev-windows-x64.zip" VirtualJaguar)
mk windows-stage-x64 virtualjaguar.exe
mk app-package-linux-x86_64 virtualjaguar_dev_amd64.deb
mk app-package-flatpak VirtualJaguar-dev-linux-x86_64.flatpak
mk app-package-flatpak-aarch64 VirtualJaguar-dev-linux-aarch64.flatpak
mk librashader-x86_64-unknown-linux-gnu librashader.so
mk ci-core-vita BUILD.json 100
mk checkpoint-origin-test-save test.json 100
mk checkpoint-origin-test-restore test.json 150
mk windows-emulated-installer-evidence RESULT.txt 100
if [ "$OS" = Darwin ]; then
  mkdir -p "$A/virtualjaguar_libretro-macos-arm64"
  printf 'int vj_t(void){return 1;}\n' > "$T/f.c"
  DEVELOPER_DIR=${DEVELOPER_DIR:-/Library/Developer/CommandLineTools} cc -shared -o "$A/virtualjaguar_libretro-macos-arm64/virtualjaguar_libretro-macos-arm64.dylib" "$T/f.c"
  codesign -s - "$A/virtualjaguar_libretro-macos-arm64/virtualjaguar_libretro-macos-arm64.dylib"
fi
bash "$S/signing-status.sh" virtualjaguar_libretro-macos-arm64.dylib true true developer-id "$A/signing-status-core-macos-arm64" >/dev/null

printf '\n== stage.sh ==\n'
cd "$ROOT" || exit 1
OUT=$(LANE=nightly GITHUB_SHA=0123456789abcdef bash "$S/stage.sh" "$A" "$T/rel" "$T/status" 2>&1); RC=$?
check_rc "stage exits 0" "$RC" 0 "$OUT"
check_has "shipped file staged" "$(ls "$T/rel")" "virtualjaguar_libretro-linux-x86_64.so"
check_lacks "librashader intermediate excluded" "$(ls "$T/rel")" "librashader"
check_lacks "ci-core intermediate excluded" "$(ls "$T/rel")" "BUILD.json"
check_lacks "checkpoint evidence excluded" "$(ls "$T/rel")" "test.json"
check_lacks "installer evidence excluded" "$(ls "$T/rel")" "RESULT.txt"
check_lacks "windows-stage intermediate excluded" "$(ls "$T/rel")" "virtualjaguar.exe"
check_lacks "signing sidecar is not a release asset" "$(ls "$T/rel")" ".status"
check_has "sidecar collected for the gate" "$(ls "$T/status")" "virtualjaguar_libretro-macos-arm64.dylib.status"
check_has "nightly .info is relabelled" "$(cat "$T/rel/virtualjaguar_libretro.info")" "-nightly-0123456"
if have sha256sum; then (cd "$T/rel" && sha256sum --check --quiet SHA256SUMS.txt) && pass "SHA256SUMS.txt checks" || fail "SHA256SUMS.txt checks"
else (cd "$T/rel" && shasum -a 256 --check --quiet SHA256SUMS.txt) && pass "SHA256SUMS.txt checks" || fail "SHA256SUMS.txt checks"; fi
check_lacks "SHA256SUMS.txt does not list itself" "$(cat "$T/rel/SHA256SUMS.txt")" " SHA256SUMS.txt"
OUT=$(LANE=release bash "$S/stage.sh" "$A" "$T/rel-tag" "$T/status-tag" 2>&1)
check_has "release .info kept verbatim" "$(cat "$T/rel-tag/virtualjaguar_libretro.info")" "$(sed -n 's/^display_version = //p' dist/info/virtualjaguar_libretro.info)"
# Every build artifact carries the repository's dist/info/*.info: identical copies are fine.
mkdir -p "$A/virtualjaguar_libretro-linux-x86_64/info" "$A/virtualjaguar_libretro-ios-arm64/info"
cp dist/info/virtualjaguar_libretro.info "$A/virtualjaguar_libretro-linux-x86_64/info/"
sed 's/$/\r/' dist/info/virtualjaguar_libretro.info > "$A/virtualjaguar_libretro-ios-arm64/info/virtualjaguar_libretro.info"   # a CRLF (Windows checkout) copy
OUT=$(LANE=nightly GITHUB_SHA=0123456789abcdef bash "$S/stage.sh" "$A" "$T/rel-same" "$T/status-same" 2>&1); RC=$?
check_rc "the .info copies in every dist/ (even a CRLF one) are ignored" "$RC" 0 "$OUT"
check_has "... and the lane's .info still wins" "$(cat "$T/rel-same/virtualjaguar_libretro.info")" "-nightly-0123456"
# A re-run attempt downloads the earlier attempt's own outputs as artifacts too.
mkdir -p "$A/release-staged" "$A/release-signing-status" "$A/signing-table"
printf 'stale  SHA256SUMS.txt\n' > "$A/release-staged/SHA256SUMS.txt"
printf 'stale readme\n' > "$A/release-signing-status/README.txt"
printf 'stale=1\n' > "$A/release-signing-status/cue2cdi-macos-universal.status"
printf '| stale |\n' > "$A/signing-table/signing-table.md"
OUT=$(LANE=nightly GITHUB_SHA=0123456789abcdef bash "$S/stage.sh" "$A" "$T/rel-rerun" "$T/status-rerun" 2>&1); RC=$?
check_rc "re-run: stage exits 0" "$RC" 0 "$OUT"
check_lacks "re-run: earlier attempt's sidecars are not staged" "$(ls "$T/rel-rerun")" ".status"
check_lacks "re-run: earlier attempt's README is not staged" "$(ls "$T/rel-rerun")" "README.txt"
check_lacks "re-run: earlier attempt's signing table is not staged" "$(ls "$T/rel-rerun")" "signing-table"
check_lacks "re-run: earlier attempt's sidecars are not re-collected" "$(ls "$T/status-rerun")" "cue2cdi-macos-universal.status"
check_lacks "re-run: stale SHA256SUMS.txt is not listed" "$(cat "$T/rel-rerun/SHA256SUMS.txt")" " SHA256SUMS.txt"
if have sha256sum; then (cd "$T/rel-rerun" && sha256sum --check --quiet SHA256SUMS.txt) && pass "re-run: SHA256SUMS.txt checks" || fail "re-run: SHA256SUMS.txt checks"
else (cd "$T/rel-rerun" && shasum -a 256 --check --quiet SHA256SUMS.txt) && pass "re-run: SHA256SUMS.txt checks" || fail "re-run: SHA256SUMS.txt checks"; fi
command rm -rf "$A/release-staged" "$A/release-signing-status" "$A/signing-table"
mk dup virtualjaguar_libretro-linux-x86_64.so
OUT=$(LANE=nightly bash "$S/stage.sh" "$A" "$T/rel-dup" "$T/status-dup" 2>&1); RC=$?
check_rc "differing files under one asset name are an error" "$RC" 1 "$OUT"
check_has "duplicate named" "$OUT" "two artifacts ship different files named virtualjaguar_libretro-linux-x86_64.so"
command rm -rf "$A/dup"

printf '\n== sign-sums.sh ==\n'
OUT=$(MINISIGN_SECRET_KEY='' GITHUB_OUTPUT="$T/out1" bash "$S/sign-sums.sh" "$T/rel" 2>&1); RC=$?
check_rc "no secret: exits 0" "$RC" 0 "$OUT"
check_has "no secret: loud warning" "$OUT" "::warning title=SHA256SUMS.txt is NOT signed::"
check_has "no secret: signed=false" "$(cat "$T/out1")" "signed=false"
[ ! -e "$T/rel/SHA256SUMS.txt.minisig" ] && pass "no secret: no .minisig" || fail "no secret: no .minisig"
# The release key is Ed25519. minisign 2.0 makes SLH-DSA keys (signature in
# .minisig2) unless told -E, an option 0.12 and older reject.
mk_minikey() { # base path
  printf 'pw\npw\n' | minisign -G -E -f -p "$1.pub" -s "$1.key" >/dev/null 2>&1 \
    || printf 'pw\npw\n' | minisign -G -f -p "$1.pub" -s "$1.key" >/dev/null 2>&1
}
if have minisign; then
  mk_minikey "$T/k"
  mk_minikey "$T/other"
  OUT=$(MINISIGN_SECRET_KEY="$(cat "$T/k.key")" MINISIGN_PASSWORD=pw MINISIGN_PUBKEY_FILE="$T/k.pub" LANE=nightly GITHUB_OUTPUT="$T/out2" bash "$S/sign-sums.sh" "$T/rel" 2>&1); RC=$?
  check_rc "signs with a key" "$RC" 0 "$OUT"
  check_has "signed=true" "$(cat "$T/out2")" "signed=true"
  [ -s "$T/rel/SHA256SUMS.txt.minisig" ] && minisign -Vm "$T/rel/SHA256SUMS.txt" -p "$T/k.pub" -q >/dev/null 2>&1 && pass ".minisig verifies with the public key" || fail ".minisig verifies with the public key"
  check_has "trusted comment names the lane" "$(cat "$T/rel/SHA256SUMS.txt.minisig")" "virtualjaguar-libretro nightly"
  OUT=$(MINISIGN_SECRET_KEY="$(cat "$T/k.key")" MINISIGN_PASSWORD=pw MINISIGN_PUBKEY_FILE="$T/other.pub" GITHUB_REF=refs/heads/develop GITHUB_OUTPUT="$T/out3" bash "$S/sign-sums.sh" "$T/rel" 2>&1); RC=$?
  check_rc "key/pubkey mismatch on develop: warns" "$RC" 0 "$OUT"
  check_has "mismatch message" "$OUT" "not a pair"
  [ ! -e "$T/rel/SHA256SUMS.txt.minisig" ] && pass "mismatch: signature dropped" || fail "mismatch: signature dropped"
  OUT=$(MINISIGN_SECRET_KEY="$(cat "$T/k.key")" MINISIGN_PASSWORD=pw MINISIGN_PUBKEY_FILE="$T/other.pub" GITHUB_REF=refs/tags/v9.9.9 GITHUB_OUTPUT="$T/out4" bash "$S/sign-sums.sh" "$T/rel" 2>&1); RC=$?
  check_rc "key/pubkey mismatch on a tag: fails" "$RC" 1 "$OUT"
  # leave a good signature in place for the gate tests
  MINISIGN_SECRET_KEY="$(cat "$T/k.key")" MINISIGN_PASSWORD=pw MINISIGN_PUBKEY_FILE="$T/k.pub" GITHUB_OUTPUT=/dev/null bash "$S/sign-sums.sh" "$T/rel" >/dev/null 2>&1
else
  echo "  skip minisign tests (minisign not installed)"
fi

printf '\n== verify.sh ==\n'
gate() { # mode [env...]  -> OUT RC, table in $T/table.md
  _m=$1; shift
  OUT=$(env "$@" bash "$S/verify.sh" "$T/rel" "$T/status" "$_m" "$T/table.md" 2>&1); RC=$?
}
NOPUB="MINISIGN_PUBKEY_FILE=$T/none.pub APPIMAGE_PUBKEY_FILE=$T/none.asc"
# shellcheck disable=SC2086
gate warn $NOPUB
check_rc "warn mode exits 0" "$RC" 0 "$OUT"
check_has "table header" "$OUT" "| Asset | Class | Platform signature | Notarized | Attested | Result |"
check_has "attestation column skipped in tests" "$OUT" "| skipped |"
check_has "ios row is n/a" "$OUT" "| \`virtualjaguar_libretro-ios-arm64.dylib\` | ios | n/a (signed by the app that embeds it)"
check_has "windows unsigned is expected today" "$OUT" "| \`virtualjaguar_libretro-windows-x86_64.dll\` | windows-pe |"
# Both Flatpak bundles (#1156) are release assets of one class: no platform signature exists, attestation only.
check_has "x86_64 flatpak row" "$OUT" "| \`VirtualJaguar-dev-linux-x86_64.flatpak\` | flatpak | n/a | n/a | skipped | ✅ |"
check_has "aarch64 flatpak row" "$OUT" "| \`VirtualJaguar-dev-linux-aarch64.flatpak\` | flatpak | n/a | n/a | skipped | ✅ |"
check_lacks "windows row does not fail while expected unsigned" "$OUT" "no Authenticode signature"
check_has "app zip row counts every PE file inside" "$OUT" "| \`VirtualJaguar-dev-windows-x64.zip\` | windows-app-zip |"
check_has "app zip row summarises the PE files" "$OUT" "(3 PE files) |"
# shellcheck disable=SC2086
gate strict $NOPUB WINDOWS_APP_EXPECT=signed
check_rc "flipping the Windows app expectation makes the unsigned installer and zip fail" "$RC" 1 "$OUT"
check_has "names the unsigned installer" "$OUT" "::error title=release signing gate::VirtualJaguar-dev-windows-x64-setup.exe:"
check_has "names the first unsigned file inside the zip" "$OUT" "::error title=release signing gate::VirtualJaguar-dev-windows-x64.zip: 3 of 3 PE files unsigned: VirtualJaguar/librashader.dll:"
check_lacks "the core DLL keeps its own expectation" "$OUT" "::error title=release signing gate::virtualjaguar_libretro-windows-x86_64.dll"
# shellcheck disable=SC2086
gate strict $NOPUB WINDOWS_EXPECT=signed
check_rc "flipping the Windows core/tool expectation makes the unsigned core DLL fail" "$RC" 1 "$OUT"
check_has "names the unsigned core DLL" "$OUT" "::error title=release signing gate::virtualjaguar_libretro-windows-x86_64.dll:"
check_lacks "the app packages keep their own expectation" "$OUT" "::error title=release signing gate::VirtualJaguar-dev-windows-x64"
# A long successful osslsigncode report must be consumed completely under pipefail.
mkdir -p "$T/signature-tools"
cat > "$T/signature-tools/osslsigncode" <<'SH'
#!/usr/bin/env bash
printf 'Signer\x27s certificate\nSubject: /CN=Fixture Signer\nTimestamp Server Signature verification: ok\n'
head -c 1048576 /dev/zero | tr '\0' x
printf '\n'
exit "${VJ_FAKE_SIGNATURE_EXIT:-0}"
SH
chmod +x "$T/signature-tools/osslsigncode"
# shellcheck disable=SC2086
gate warn $NOPUB "PATH=$T/signature-tools:$PATH" WINDOWS_APP_EXPECT=signed WINDOWS_EXPECT=signed
check_lacks "long valid signature report never trips pipefail" "$OUT" 'Broken pipe'
check_has "long valid signature report accepted" "$OUT" 'Authenticode (Fixture Signer)'
check_lacks "long valid signature is never labelled invalid" "$OUT" 'invalid (Fixture Signer)'
# shellcheck disable=SC2086
gate warn $NOPUB "PATH=$T/signature-tools:$PATH" VJ_FAKE_SIGNATURE_EXIT=1 WINDOWS_APP_EXPECT=signed
check_has "a failed verification stays invalid even with a timestamp line" "$OUT" 'invalid (Fixture Signer)'

if [ "$OS" = Darwin ]; then
  # shellcheck disable=SC2086
  gate strict $NOPUB
  check_rc "strict: ad-hoc dylib fails" "$RC" 1 "$OUT"
  check_has "ad-hoc reported" "$OUT" "| macos-core | ad-hoc | yes | skipped | ❌ not Developer ID signed (ad-hoc) |"
  # shellcheck disable=SC2086
  gate warn $NOPUB
  check_has "warn: same finding as a warning" "$OUT" "::warning title=release signing gate::virtualjaguar_libretro-macos-arm64.dylib: not Developer ID signed (ad-hoc)"
fi
if have minisign && [ -f "$T/rel/SHA256SUMS.txt.minisig" ]; then
  gate strict "MINISIGN_PUBKEY_FILE=$T/k.pub" "APPIMAGE_PUBKEY_FILE=$T/none.asc" WINDOWS_EXPECT=unsigned WINDOWS_APP_EXPECT=unsigned
  check_has "checksum signature verified with the committed key" "$OUT" "| \`SHA256SUMS.txt\` | checksums | minisign (verified) |"
  mv "$T/rel/SHA256SUMS.txt.minisig" "$T/sig.bak"
  gate strict "MINISIGN_PUBKEY_FILE=$T/k.pub" "APPIMAGE_PUBKEY_FILE=$T/none.asc"
  check_rc "public key committed + no .minisig: strict fails" "$RC" 1 "$OUT"
  check_has "missing signature named" "$OUT" "SHA256SUMS.txt.minisig is missing"
  mv "$T/sig.bak" "$T/rel/SHA256SUMS.txt.minisig"
  gate strict "MINISIGN_PUBKEY_FILE=$T/other.pub" "APPIMAGE_PUBKEY_FILE=$T/none.asc"
  check_rc "signature by another key: strict fails" "$RC" 1 "$OUT"
  check_has "bad signature reported" "$OUT" "minisign (BAD signature)"
fi
# tampered checksum list
cp "$T/rel/SHA256SUMS.txt" "$T/sums.bak"
sed -i.orig '1s/^[0-9a-f]\{64\}/0000000000000000000000000000000000000000000000000000000000000000/' "$T/rel/SHA256SUMS.txt"
# shellcheck disable=SC2086
gate strict $NOPUB
check_has "tampered SHA256SUMS.txt fails" "$OUT" "SHA256SUMS.txt does not match the staged files"
cp "$T/sums.bak" "$T/rel/SHA256SUMS.txt"; command rm -f "$T/rel/SHA256SUMS.txt.orig"

printf '\n== release notes ==\n'
mkdir -p "$T/notes"
repo=libretro/virtualjaguar-libretro
download_url="https://github.com/$repo/releases/download/v3.11.0"
touch "$T/notes/virtualjaguar_libretro-linux-x86_64.so"
OUT=$(bash "$S/body-downloads.sh" "$T/notes" "$download_url" v3.11.0 2>&1); RC=$?
check_rc "core-only table renders" "$RC" 0 "$OUT"
check_lacks "core-only table omits the app column" "$OUT" "Standalone app"
check_has "core link uses the release tag" "$OUT" "$download_url/virtualjaguar_libretro-linux-x86_64.so"
touch "$T/notes/VirtualJaguar-3.11.0-windows-x64-setup.exe" "$T/notes/virtualjaguar_3.11.0_amd64.deb"
OUT=$(bash "$S/body-downloads.sh" "$T/notes" "$download_url" v3.11.0 2>&1); RC=$?
check_rc "tagged package table renders" "$RC" 0 "$OUT"
check_has "tagged installer uses the versioned asset name" "$OUT" "$download_url/VirtualJaguar-3.11.0-windows-x64-setup.exe"
check_has "tagged Debian package uses the versioned asset name" "$OUT" "$download_url/virtualjaguar_3.11.0_amd64.deb"
check_lacks "unstaged ARM64 installer is omitted" "$OUT" "windows-arm64-setup.exe"
touch "$T/notes/virtualjaguar_libretro-windows-arm64.dll" "$T/notes/virtualjaguar_3.11.0_arm64.deb"
OUT=$(bash "$S/body-downloads.sh" "$T/notes" "$download_url" v3.11.0 2>&1); RC=$?
check_has "Windows ARM64 core is linked" "$OUT" "$download_url/virtualjaguar_libretro-windows-arm64.dll"
check_has "Pi app uses ARM64 Debian package" "$OUT" "$download_url/virtualjaguar_3.11.0_arm64.deb"
check_has "Pi graphics limitations are explicit" "$OUT" "GPU compatibility unverified"
check_has "Pi shader setup is linked" "$OUT" "docs/raspberry-pi-app.md"
OUT=$(GITHUB_SHA=immutable-build-sha bash "$S/body-downloads.sh" "$T/notes" "$download_url" v3.11.0 2>&1)
check_has "Pi setup link follows the publishing commit, including nightlies" "$OUT" "blob/immutable-build-sha/docs/raspberry-pi-app.md"
# The release/** lane: packages named `prerelease`, published on the rolling
# `release-candidate` tag, so the file label is passed apart from the tag.
mkdir -p "$T/rc"
rc_url="https://github.com/$repo/releases/download/release-candidate"
touch "$T/rc/virtualjaguar_libretro-linux-x86_64.so" "$T/rc/VirtualJaguar-prerelease-macos-universal.zip" \
  "$T/rc/VirtualJaguar-prerelease-windows-x64-setup.exe" "$T/rc/virtualjaguar_prerelease_amd64.deb"
OUT=$(bash "$S/body-downloads.sh" "$T/rc" "$rc_url" release-candidate prerelease 2>&1); RC=$?
check_rc "release-candidate table renders" "$RC" 0 "$OUT"
check_has "release-candidate installer keeps the prerelease file label under the new tag" "$OUT" "$rc_url/VirtualJaguar-prerelease-windows-x64-setup.exe"
check_has "release-candidate Debian package keeps the prerelease file label" "$OUT" "$rc_url/virtualjaguar_prerelease_amd64.deb"
check_has "release-candidate body points away from the stable Homebrew tap" "$OUT" "For this build, use the [universal macOS ZIP]($rc_url/VirtualJaguar-prerelease-macos-universal.zip)"
check_lacks "release-candidate body does not offer the stable Homebrew install" "$OUT" "brew install --cask"
OUT=$(bash "$S/body-downloads.sh" "$T/rc" "$rc_url" release-candidate 2>&1); RC=$?
check_lacks "without the file label the tag is not guessed into package names" "$OUT" "Standalone app"
# The develop lane the same way: packages named `nightly`, published on the
# rolling `nightly-build` tag (GitHub refuses the tag name `nightly`).
mkdir -p "$T/nb"
nb_url="https://github.com/$repo/releases/download/nightly-build"
touch "$T/nb/virtualjaguar_libretro-linux-x86_64.so" "$T/nb/VirtualJaguar-nightly-macos-universal.zip" \
  "$T/nb/VirtualJaguar-nightly-windows-x64-setup.exe" "$T/nb/virtualjaguar_nightly_amd64.deb"
OUT=$(bash "$S/body-downloads.sh" "$T/nb" "$nb_url" nightly-build nightly 2>&1); RC=$?
check_rc "nightly-build table renders" "$RC" 0 "$OUT"
check_has "nightly installer keeps the nightly file label under the nightly-build tag" "$OUT" "$nb_url/VirtualJaguar-nightly-windows-x64-setup.exe"
check_has "nightly Debian package keeps the nightly file label" "$OUT" "$nb_url/virtualjaguar_nightly_amd64.deb"
check_has "nightly body points away from the stable Homebrew tap" "$OUT" "For this build, use the [universal macOS ZIP]($nb_url/VirtualJaguar-nightly-macos-universal.zip)"
check_lacks "nightly body does not offer the stable Homebrew install" "$OUT" "brew install --cask"
check_lacks "nightly body has no link on the refused nightly tag" "$OUT" "releases/download/nightly/"


OUT=$(bash "$S/body-signing.sh" "$T/rel" "$T/table.md" "$repo" master "$download_url" 2>&1); RC=$?
check_rc "linked signing table renders" "$RC" 0 "$OUT"
check_has "signing table is collapsed by default" "$OUT" '<details><summary>All files and signing status</summary>'
check_has "signing result remains beside the linked file" "$OUT" "[\`virtualjaguar_libretro-linux-x86_64.so\`]($download_url/virtualjaguar_libretro-linux-x86_64.so) | core-or-tool | n/a | n/a | skipped | ✅ |"

printf '\n== verify-appimage.py ==\n'
python3 -I "$HERE/fake_appimage.py" "$T/unsigned.AppImage"
OUT=$(python3 -I "$VA" "$T/unsigned.AppImage" 2>&1); RC=$?
check_rc "unsigned image: exit 1" "$RC" 1 "$OUT"
check_has "unsigned message" "$OUT" "not signed (empty .sha256_sig section)"
OUT=$(python3 -I "$VA" "$T/sums.bak" 2>&1); RC=$?
check_rc "not an ELF: exit 4" "$RC" 4 "$OUT"
if have gpg; then
  export GNUPGHOME="$T/gnupg"; mkdir -p "$GNUPGHOME"; chmod 700 "$GNUPGHOME"
  gpg --batch --quiet --pinentry-mode loopback --passphrase '' --quick-gen-key 'VJ test key <t@example.invalid>' ed25519 sign never 2>/dev/null
  gpg --batch --quiet --pinentry-mode loopback --passphrase '' --quick-gen-key 'VJ other key <o@example.invalid>' ed25519 sign never 2>/dev/null
  FPR=$(gpg --batch --with-colons --list-keys 't@example.invalid' | awk -F: '$1=="fpr"{print $10; exit}')
  gpg --batch --armor --export "$FPR" > "$T/pub.asc"
  gpg --batch --armor --export 'o@example.invalid' > "$T/otherpub.asc"
  DIG=$(python3 -I "$HERE/fake_appimage.py" x --digest-only)
  printf '%s' "$DIG" > "$T/digest.txt"
  gpg --batch --quiet --pinentry-mode loopback --passphrase '' --local-user "$FPR" --armor --textmode --detach-sign --output "$T/sig.asc" "$T/digest.txt"
  python3 -I "$HERE/fake_appimage.py" "$T/signed.AppImage" --sig "$T/sig.asc" --key "$T/pub.asc"
  unset GNUPGHOME
  OUT=$(python3 -I "$VA" "$T/signed.AppImage" 2>&1); RC=$?
  check_rc "signed image verifies with the embedded key" "$RC" 0 "$OUT"
  check_has "fingerprint reported" "$OUT" "good signature from $FPR"
  OUT=$(python3 -I "$VA" "$T/signed.AppImage" --pubkey "$T/pub.asc" --json 2>&1); RC=$?
  check_rc "verifies against the project key" "$RC" 0 "$OUT"
  check_has "json says matches_pubkey" "$OUT" '"matches_pubkey": true'
  OUT=$(python3 -I "$VA" "$T/signed.AppImage" --pubkey "$T/otherpub.asc" 2>&1); RC=$?
  check_rc "another project key: exit 3" "$RC" 3 "$OUT"
  python3 -I "$HERE/fake_appimage.py" "$T/tampered.AppImage" --sig "$T/sig.asc" --key "$T/pub.asc" --payload-byte 66
  OUT=$(python3 -I "$VA" "$T/tampered.AppImage" 2>&1); RC=$?
  check_rc "tampered payload: exit 2" "$RC" 2 "$OUT"
  check_has "bad signature message" "$OUT" "BAD signature"
  # the gate's AppImage row
  cp "$T/signed.AppImage" "$T/rel/VirtualJaguar-dev-linux-x86_64.AppImage"
  cp "$T/unsigned.AppImage" "$T/rel/VirtualJaguar-dev-linux-aarch64.AppImage"
  ( cd "$T/rel" && command rm -f SHA256SUMS.txt && { sha256sum -- * 2>/dev/null || shasum -a 256 -- *; } > "$T/s.tmp" && mv "$T/s.tmp" SHA256SUMS.txt )
  command rm -f "$T/rel/SHA256SUMS.txt.minisig"
  gate strict "MINISIGN_PUBKEY_FILE=$T/none.pub" "APPIMAGE_PUBKEY_FILE=$T/pub.asc"
  check_rc "appimage key committed: the unsigned one fails strict" "$RC" 1 "$OUT"
  check_has "signed AppImage row" "$OUT" "| \`VirtualJaguar-dev-linux-x86_64.AppImage\` | appimage | GPG $FPR | n/a | skipped | ✅ |"
  check_has "unsigned AppImage row" "$OUT" "VirtualJaguar-dev-linux-aarch64.AppImage: no embedded GPG signature (none)"
  gate strict "MINISIGN_PUBKEY_FILE=$T/none.pub" "APPIMAGE_PUBKEY_FILE=$T/otherpub.asc"
  check_has "AppImage signed by another key fails" "$OUT" "VirtualJaguar-dev-linux-x86_64.AppImage: signed by another key"
else
  echo "  skip gpg tests (gpg not installed)"
fi

if [ "${VJ_TEST_REAL_APPIMAGE:-0}" = 1 ] && [ "$OS" = Linux ]; then
  printf '\n== real appimagetool --sign (network) ==\n'
  arch=$(uname -m)
  case "$arch" in x86_64) sha=ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0 ;; aarch64) sha=f0837e7448a0c1e4e650a93bb3e85802546e60654ef287576f46c71c126a9158 ;; *) sha= ;; esac
  if [ -n "$sha" ] && have gpg; then
    curl -fsSL --retry 3 -o "$T/appimagetool" "https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-$arch.AppImage"
    echo "$sha  $T/appimagetool" | sha256sum -c - >/dev/null && chmod +x "$T/appimagetool"
    export GNUPGHOME="$T/gnupg2"; mkdir -p "$GNUPGHOME"; chmod 700 "$GNUPGHOME"
    printf 'allow-loopback-pinentry\n' > "$GNUPGHOME/gpg-agent.conf"
    gpg --batch --quiet --pinentry-mode loopback --passphrase 'secret' --quick-gen-key 'VJ ci key <ci@example.invalid>' ed25519 sign never 2>/dev/null
    FPR2=$(gpg --batch --with-colons --list-keys 'ci@example.invalid' | awk -F: '$1=="fpr"{print $10; exit}')
    gpg --batch --armor --export "$FPR2" > "$T/cipub.asc"
    d="$T/AppDir"; mkdir -p "$d/usr/bin" "$d/usr/share/applications" "$d/usr/share/icons/hicolor/256x256/apps"
    printf '#!/bin/sh\necho hi\n' > "$d/usr/bin/hello"; chmod +x "$d/usr/bin/hello"
    printf '#!/bin/sh\nexec "$(dirname "$0")/usr/bin/hello" "$@"\n' > "$d/AppRun"; chmod +x "$d/AppRun"
    printf '[Desktop Entry]\nType=Application\nName=hello\nExec=hello\nIcon=hello\nCategories=Utility;\n' > "$d/hello.desktop"
    printf '\211PNG\r\n\032\n' > "$d/hello.png"; cp "$d/hello.png" "$d/usr/share/icons/hicolor/256x256/apps/hello.png"
    OUT=$(APPIMAGE_EXTRACT_AND_RUN=1 ARCH="$arch" APPIMAGETOOL_SIGN_PASSPHRASE=secret "$T/appimagetool" --no-appstream --sign --sign-key "$FPR2" "$d" "$T/hello.AppImage" 2>&1); RC=$?
    check_rc "appimagetool --sign succeeds with a passphrase from the environment" "$RC" 0 "$OUT"
    unset GNUPGHOME
    OUT=$(python3 -I "$VA" "$T/hello.AppImage" --pubkey "$T/cipub.asc" 2>&1); RC=$?
    check_rc "real signed AppImage verifies" "$RC" 0 "$OUT"
    check_has "real fingerprint" "$OUT" "good signature from $FPR2"
  else
    echo "  skip (unsupported arch or no gpg)"
  fi
fi

# The rolling-release scripts against a fake gh: which requests they make, and
# what a failure is reported as.  The fake logs each call by what it is (GET /
# PATCH / POST on the tag ref, RULESETS, RELEASE lookup, CREATE release) and
# answers it from GH_<that>: `ok`, `ok:<output>` (what gh would print, after
# --jq), or the error text gh would print.
mkdir -p "$T/ghbin"
cat > "$T/ghbin/gh" <<'GH'
#!/usr/bin/env bash
if [ "$1" = release ] && [ "$2" = create ]; then
  call=CREATE; r=$GH_CREATE
else
  path=$2; method=GET
  while [ $# -gt 0 ]; do [ "$1" = "-X" ] && method=$2; shift; done
  case "$path" in
    */rulesets*)       call=RULESETS; r=$GH_RULESETS ;;
    */releases/tags/*) call=RELEASE; r=$GH_RELEASE ;;
    *) call=$method
       case "$method" in GET) r=$GH_GET ;; PATCH) r=$GH_PATCH ;; POST) r=$GH_POST ;; esac ;;
  esac
fi
echo "$call" >> "$GH_LOG"
case "$r" in
  ok) exit 0 ;;
  ok:*) [ -z "${r#ok:}" ] || printf '%b\n' "${r#ok:}"; exit 0 ;;
esac
printf 'gh: %s\n' "$r" >&2
exit 1
GH
chmod +x "$T/ghbin/gh"
# fakegh <script> <args...>: run with the GH_* answers already exported.
fakegh() {
  : > "$T/gh.log"
  OUT=$(PATH="$T/ghbin:$PATH" GH_LOG="$T/gh.log" REPO="$repo" bash "$S/$1" "${@:2}" 2>&1); RC=$?
  CALLS=$(tr '\n' ' ' < "$T/gh.log")
}
tagmove() { # GET PATCH POST [RULESETS]
  GH_GET=$1 GH_PATCH=$2 GH_POST=$3 GH_RULESETS=${4:-unused} \
    fakegh move-rolling-tag.sh nightly-build 0123abc
}
RULE_TEXT="Repository rule violations found
Cannot create ref due to creations being restricted (HTTP 422)"

tagmove ok ok unused
check_rc "existing tag is moved" "$RC" 0 "$OUT"
check_has "... with a lookup and an update, no create" "[$CALLS]" "[GET PATCH ]"
tagmove ok "Resource not accessible by integration (HTTP 403)" unused
check_rc "existing tag that cannot be moved fails" "$RC" 1 "$OUT"
check_has "... and is not followed by a create" "[$CALLS]" "[GET PATCH ]"
check_has "... reports the update error" "$OUT" "exists but could not be moved to 0123abc: gh: Resource not accessible by integration (HTTP 403)"
check_lacks "... without advice to rename the tag" "$OUT" "new tag name"
tagmove "Not Found (HTTP 404)" unused ok
check_rc "missing tag is created" "$RC" 0 "$OUT"
check_has "... with a lookup and a create, no update" "[$CALLS]" "[GET POST ]"
# A rule refusal is a burned name only when no active ruleset targets tags.
tagmove "Not Found (HTTP 404)" unused "$RULE_TEXT" "ok:"
check_rc "rule refusal with no tag ruleset fails" "$RC" 1 "$OUT"
check_has "... after looking up the tag rulesets" "[$CALLS]" "[GET POST RULESETS ]"
check_has "... names the refused tag name" "$OUT" "::error title=Tag name 'nightly-build' is refused::"
check_has "... quotes GitHub's answer on one line" "$OUT" "Repository rule violations found Cannot create ref due to creations being restricted (HTTP 422)."
check_has "... says no ruleset targets tags" "$OUT" "No active ruleset targets tags"
check_has "... and only then advises a new tag name" "$OUT" "Give this lane a new tag name"
tagmove "Not Found (HTTP 404)" unused "$RULE_TEXT" "ok:release tags\nlegacy"
check_rc "rule refusal with a tag ruleset fails" "$RC" 1 "$OUT"
check_has "... names the ruleset block" "$OUT" "::error title=Tag 'nightly-build' is blocked by a ruleset::"
check_has "... lists the active tag rulesets" "$OUT" "Active tag rulesets for this repository: 'release tags', 'legacy'."
check_has "... quotes GitHub's answer" "$OUT" "creations being restricted (HTTP 422)"
check_lacks "... without calling the name burned" "$OUT" "immutable release was deleted"
check_lacks "... without advice to rename the tag" "$OUT" "new tag name"
tagmove "Not Found (HTTP 404)" unused "$RULE_TEXT" "Bad Gateway (HTTP 502)"
check_rc "rule refusal whose rulesets cannot be read fails" "$RC" 1 "$OUT"
check_has "... says the rule is not known" "$OUT" "could not be read (gh: Bad Gateway (HTTP 502)), so it is not known which rule"
check_has "... still prints GitHub's answer in full" "$OUT" "gh: Repository rule violations found"
check_lacks "... without advice to rename the tag" "$OUT" "Give this lane a new tag name"
tagmove "Not Found (HTTP 404)" unused "Validation Failed: tag_name was used by an immutable release (HTTP 422)"
check_rc "explicitly burned tag name fails" "$RC" 1 "$OUT"
check_has "... without a rulesets lookup" "[$CALLS]" "[GET POST ]"
check_has "... names the refused tag name" "$OUT" "::error title=Tag name 'nightly-build' is refused::"
check_has "... and advises a new tag name" "$OUT" "Give this lane a new tag name"
tagmove "Not Found (HTTP 404)" unused "Reference update failed (HTTP 500)"
check_rc "missing tag that cannot be created for another reason fails" "$RC" 1 "$OUT"
check_has "... reports the create error" "$OUT" "does not exist and could not be created at 0123abc: gh: Reference update failed (HTTP 500)"
check_lacks "... without advice to rename the tag" "$OUT" "new tag name"
tagmove "Bad Gateway (HTTP 502)" unused unused
check_rc "failed lookup fails" "$RC" 1 "$OUT"
check_has "... before any write" "[$CALLS]" "[GET ]"
check_has "... reports the lookup error" "$OUT" "neither moved nor created: gh: Bad Gateway (HTTP 502)"
check_lacks "... without advice to rename the tag" "$OUT" "new tag name"

# check-rolling-release.sh: the nightly job's first GitHub request.  Only a 404
# is "no release yet"; any other failed lookup stops the job.
relcheck() { GH_RELEASE=$1 fakegh check-rolling-release.sh nightly-build; }
relcheck "Not Found (HTTP 404)"
check_rc "no release on the tag yet passes" "$RC" 0 "$OUT"
check_has "... and says so" "$OUT" "immutable=no published release"
relcheck "ok:false"
check_rc "mutable release passes" "$RC" 0 "$OUT"
check_has "... and says so" "$OUT" "immutable=false"
relcheck "ok:true"
check_rc "immutable release is refused" "$RC" 1 "$OUT"
check_has "... with the cause" "$OUT" "::error title=Rolling release 'nightly-build' is immutable::"
check_has "... and a warning not to delete it" "$OUT" "Do NOT delete the release"
for e in "Bad Gateway (HTTP 502)" "API rate limit exceeded for installation (HTTP 403)" "Bad credentials (HTTP 401)"; do
  relcheck "$e"
  check_rc "release lookup failure ($e) stops the job" "$RC" 1 "$OUT"
  check_has "... with only the lookup made" "[$CALLS]" "[RELEASE ]"
  check_has "... saying the check could not run" "$OUT" "::error title=Cannot check the 'nightly-build' release::"
  check_has "... quoting gh" "$OUT" "gh: $e"
  check_lacks "... and not as 'no release'" "$OUT" "no published release"
done

# create-rolling-release.sh: the rename advice only for an explicitly burned name.
printf 'notes\n' > "$T/notes.md"; printf 'x\n' > "$T/asset.bin"
relcreate() { GH_CREATE=$1 fakegh create-rolling-release.sh nightly-build "Nightly abc" "$T/notes.md" 0123abc "$T/asset.bin"; }
relcreate ok
check_rc "first publish succeeds" "$RC" 0 "$OUT"
check_has "... with one create" "[$CALLS]" "[CREATE ]"
relcreate "Validation Failed: tag_name was used by an immutable release (HTTP 422)"
check_rc "publish on a burned name fails" "$RC" 1 "$OUT"
check_has "... calls the name burned" "$OUT" "::error title=Tag name 'nightly-build' is burned::"
check_has "... and advises a new tag name" "$OUT" "Give this lane a new tag name"
relcreate "Cannot delete asset from an immutable release (HTTP 422)"
check_rc "other immutable-release error fails" "$RC" 1 "$OUT"
check_has "... reported as it came" "$OUT" "::error title=Cannot publish the 'nightly-build' release::Creating the 'nightly-build' release failed: gh: Cannot delete asset from an immutable release (HTTP 422)."
check_lacks "... without calling the name burned" "$OUT" "is burned"
check_lacks "... without advice to rename the tag" "$OUT" "new tag name"
relcreate "Repository rule violations found (HTTP 422)"
check_rc "rule refusal on publish fails" "$RC" 1 "$OUT"
check_lacks "... without advice to rename the tag" "$OUT" "new tag name"

printf '\n%s passed, %s failed\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
