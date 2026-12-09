#!/usr/bin/env bash
# Point a rolling tag at a commit: move it when it exists, create it when it
# does not (the first run of a lane).
# Usage: REPO=owner/name bash scripts/release/move-rolling-tag.sh <tag> <sha>
# Needs gh with a token that may write contents (GH_TOKEN).
#
# The lookup decides which of the two it is, so a failure is reported for what
# it was.  An existing tag that cannot be moved is never followed by a create
# (that would only add "Reference already exists" on top of the real error),
# and the advice to rename the lane's tag is given only when GitHub's answer
# says the name itself is refused.
set -euo pipefail
tag=${1:?tag}
sha=${2:?commit sha}
repo=${REPO:?REPO (owner/name)}

err=$(mktemp)
trap 'rm -f "$err"' EXIT

# One line for the annotation: a ::error:: has to be a single line.
reason() { tr '\n' ' ' < "$err" | sed 's/[[:space:]]\{1,\}/ /g; s/ $//'; }
fail() {
  cat "$err" >&2
  echo "::error title=$1::$2"
  exit 1
}

if gh api "repos/$repo/git/ref/tags/$tag" --silent 2> "$err"; then
  # -F (typed) for force so it serialises as a JSON boolean; -f would send
  # the string "true", which the refs API rejects with 422.
  if gh api "repos/$repo/git/refs/tags/$tag" -X PATCH \
      -f sha="$sha" -F force=true --silent 2> "$err"; then
    echo "Moved the tag '$tag' to $sha."
    exit 0
  fi
  fail "Cannot move tag '$tag'" \
    "The tag '$tag' exists but could not be moved to $sha: $(reason). Nothing was published. This is not a problem with the tag name."
fi

if ! grep -q 'HTTP 404' "$err"; then
  fail "Cannot read tag '$tag'" \
    "Looking up the tag '$tag' failed, so it was neither moved nor created: $(reason). Nothing was published."
fi

if gh api "repos/$repo/git/refs" -X POST \
    -f ref="refs/tags/$tag" -f sha="$sha" --silent 2> "$err"; then
  echo "Created the tag '$tag' at $sha."
  exit 0
fi

if grep -Eqi 'creations being restricted|rule violation|immutable' "$err"; then
  MSG="GitHub refuses to create the tag '$tag': $(reason)."
  MSG="$MSG That is what happens to a tag name whose immutable release was deleted, and no ruleset in this repository lists it."
  MSG="$MSG Give this lane a new tag name (TAG in the nightly job's env; docs/release-process.md, 'Immutable releases')."
  fail "Tag name '$tag' is refused" "$MSG"
fi
fail "Cannot create tag '$tag'" \
  "The tag '$tag' does not exist and could not be created at $sha: $(reason). Nothing was published."
