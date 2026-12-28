#!/usr/bin/env bash
# Sign only final native packages. A retry must have identical bytes.
set -euo pipefail
umask 077
: "${MAC_KEY:?}" "${WIN_KEY:?}" "${GH_TOKEN:?}"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf '%s\n' "$MAC_KEY" > "$tmp/mac.pem"
printf '%s\n' "$WIN_KEY" > "$tmp/win.pem"
unset MAC_KEY WIN_KEY

check_key() {
  local public
  public=$(openssl pkey -in "$tmp/$1.pem" -pubout -outform DER | tail -c 32 | openssl base64 -A)
  [[ "$public" == "$2" ]] || { echo "Incorrect $1 update key" >&2; exit 1; }
}
check_key mac "$MAC_PUBLIC"
check_key win "$WIN_PUBLIC"

publish() {
  local tag=$1
  shift
  local files=() asset
  for asset in "$@"; do
    test -s "assets/$asset"
    files+=("assets/$asset")
  done
  if gh release view "$tag" -R "$REPOSITORY" --json isDraft > "$tmp/release.json"; then
    if jq -e '.isDraft' "$tmp/release.json" >/dev/null; then
      gh release upload "$tag" -R "$REPOSITORY" --clobber "${files[@]}"
    else
      gh release download "$tag" -R "$REPOSITORY" --dir "$tmp/$tag"
      for asset in "$@"; do
        cmp "$tmp/$tag/$asset" "assets/$asset"
      done
      return
    fi
  else
    gh release create "$tag" -R "$REPOSITORY" --draft --title "$tag" \
      --notes "Virtual Jaguar $CHANNEL build $BUILD from $GITHUB_SHA" "${files[@]}"
  fi
  local prerelease=false
  if [[ "$CHANNEL" == nightly ]]; then prerelease=true; fi
  gh release edit "$tag" -R "$REPOSITORY" --draft=false --prerelease="$prerelease"
}

sign() {
  local signature
  signature=$(openssl pkeyutl -sign -rawin -inkey "$tmp/$1.pem" -in "assets/$2" | openssl base64 -A)
  [[ ${#signature} == 88 ]]
  echo "$3=$signature" >> "$GITHUB_OUTPUT"
}

mac="VirtualJaguar-$TAG-macos-universal-direct.zip"
prefix="VirtualJaguar-$CHANNEL-$BUILD-windows"
publish "$TAG" "$mac"
publish "windows-direct-$CHANNEL-$BUILD" "$prefix-x64-direct-setup.exe" "$prefix-arm64-direct-setup.exe"
sign mac "$mac" mac
for arch in x64 arm64; do
  sign win "$prefix-$arch-direct-setup.exe" "$arch"
done
