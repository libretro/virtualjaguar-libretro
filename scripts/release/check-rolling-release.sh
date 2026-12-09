#!/usr/bin/env bash
# Refuse to publish onto a frozen (immutable) rolling release, before anything
# is moved or edited.
# Usage: REPO=owner/name bash scripts/release/check-rolling-release.sh <tag>
# Needs gh with a token that may read the repository (GH_TOKEN).
#
# An immutable release still accepts a new title, body and target and lets its
# tag move, and only then rejects the asset upload ("Cannot delete asset from
# an immutable release"), which leaves a release that names this commit and
# carries an older build's files.  So this runs first and changes nothing.
#
# Only a 404 means "no published release on the tag yet" (the first run of a
# lane), which the publish step handles.  Any other failed lookup (a 5xx, a
# rate limit, a bad token) means the check could not run, and the job stops.
set -euo pipefail
tag=${1:?tag}
repo=${REPO:?REPO (owner/name)}

err=$(mktemp)
trap 'rm -f "$err"' EXIT

if ! immutable=$(gh api "repos/$repo/releases/tags/$tag" --jq '.immutable // false' 2> "$err"); then
  if ! grep -q 'HTTP 404' "$err"; then
    cat "$err" >&2
    reason=$(tr '\n' ' ' < "$err" | sed 's/[[:space:]]\{1,\}/ /g; s/ $//')
    echo "::error title=Cannot check the '$tag' release::Looking up the rolling '$tag' release failed, so whether it is immutable is not known: $reason. Nothing was changed; re-run the job."
    exit 1
  fi
  immutable="no published release"
fi

if [ "$immutable" = "true" ]; then
  MSG="The rolling '$tag' release is IMMUTABLE, so its assets cannot be replaced and this job cannot publish."
  MSG="$MSG Cause: the repository setting 'Enable release immutability' (Settings > General > Releases) was on when the release was last published."
  MSG="$MSG Turning the setting off does not unfreeze an existing release."
  MSG="$MSG Do NOT delete the release to fix this: GitHub then refuses the tag name '$tag' for good ('tag_name was used by an immutable release')."
  MSG="$MSG Options: ask GitHub Support to lift immutability on this release, or move this lane to a new tag name (see docs/release-process.md, 'Immutable releases')."
  echo "::error title=Rolling release '$tag' is immutable::$MSG"
  exit 1
fi
echo "Rolling release '$tag': immutable=$immutable"
