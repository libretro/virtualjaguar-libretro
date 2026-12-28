#!/usr/bin/env bash
# Exercise both channels with disposable keys and a local release store.
set -euo pipefail
script=$PWD/scripts/release/direct-assets.sh
fixture=$(mktemp -d)
trap 'command rm -rf "$fixture"' EXIT
cd "$fixture"
mkdir assets
export PATH="$fixture:$PATH" GH_TOKEN=fixture REPOSITORY=test/fixture GITHUB_SHA=abcdef GITHUB_OUTPUT="$fixture/result"
cat > gh <<'STUB'
#!/bin/bash
case $2 in
  view) [[ -d "$3" ]] || exit 1; echo '{"isDraft":false}' ;;
  download) mkdir -p "$7"; cp "$3/"* "$7/" ;;
  create) mkdir "$3"; for arg in "$@"; do
    if [[ $arg == assets/* ]]; then cp "$arg" "$3/"; fi
  done ;;

  edit) echo "$2 $3" >> events ;;
  *) exit 2 ;;
esac
STUB
chmod +x gh
for key in MAC WIN; do
  openssl genpkey -algorithm ED25519 -out "$key.pem"
  openssl pkey -in "$key.pem" -pubout -out "$key.pub"
  export "${key}_KEY=$(cat "$key.pem")"
  export "${key}_PUBLIC=$(openssl pkey -in "$key.pem" -pubout -outform DER | tail -c 32 | openssl base64 -A)"
done
for CHANNEL in stable nightly; do
  export CHANNEL
  if [[ $CHANNEL == stable ]]; then export TAG=v3.16.0 BUILD=3.16.0; else export TAG=macos-nightly-500 BUILD=500; fi
  : > result
  for arch in mac x64 arm64; do
    if [[ $arch == mac ]]; then file=VirtualJaguar-$TAG-macos-universal-direct.zip; else file=VirtualJaguar-$CHANNEL-$BUILD-windows-$arch-direct-setup.exe; fi
    echo "$CHANNEL-$arch" > "assets/$file"
  done
  bash "$script"
  test "$(wc -l < result)" -eq 3
  GITHUB_OUTPUT=/dev/null bash "$script"
  if MAC_PUBLIC=wrong bash "$script"; then exit 1; fi
  echo changed > "assets/$file"
  if bash "$script"; then exit 1; fi
  while IFS='=' read -r arch sig; do
    echo "$sig" | openssl base64 -d > detached
    key=WIN
    if [[ $arch == mac ]]; then key=MAC; fi
    echo "$CHANNEL-$arch" > payload
    openssl pkeyutl -verify -rawin -pubin -inkey "$key.pub" -in payload -sigfile detached
  done < result
done
test "$(wc -l < events)" -eq 4
