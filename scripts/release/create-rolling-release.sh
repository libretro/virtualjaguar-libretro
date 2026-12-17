#!/usr/bin/env bash
# Publish a lane's rolling prerelease for the first time (no release on the
# tag yet; the tag itself already points at the commit).
# Usage: REPO=owner/name bash scripts/release/create-rolling-release.sh \
#          <tag> <title> <notes-file> <sha> <file>...
# Needs gh with a token that may write contents (GH_TOKEN).
#
# The advice to rename the lane's tag is given only for GitHub's explicit
# answer that the name was used by an immutable release.  Other answers that
# mention immutability ("Cannot delete asset from an immutable release",
# "state cannot be changed when release is immutable") are about a release,
# not the name, and any other failure is reported as it came.
set -euo pipefail
tag=${1:?tag}
title=${2:?title}
notes=${3:?notes file}
sha=${4:?commit sha}
shift 4
[ $# -gt 0 ] || { echo "create-rolling-release.sh: no files to publish" >&2; exit 2; }
repo=${REPO:?REPO (owner/name)}

err=$(mktemp)
trap 'rm -f "$err"' EXIT

if gh release create "$tag" --repo "$repo" \
    --title "$title" \
    --notes-file "$notes" \
    --prerelease \
    --target "$sha" \
    "$@" 2> "$err"; then
  echo "Published the '$tag' release."
  exit 0
fi

cat "$err" >&2
reason=$(tr '\n' ' ' < "$err" | sed 's/[[:space:]]\{1,\}/ /g; s/ $//')
if grep -qi 'used by an immutable release' "$err"; then
  MSG="GitHub refuses to publish a release on the tag '$tag': $reason. An immutable release on that tag was deleted, and the name cannot be used again."
  MSG="$MSG Nothing in this repository can undo that. Give this lane a new tag name (TAG in the nightly job's env; docs/release-process.md, 'Immutable releases')."
  echo "::error title=Tag name '$tag' is burned::$MSG"
else
  echo "::error title=Cannot publish the '$tag' release::Creating the '$tag' release failed: $reason."
fi
exit 1
