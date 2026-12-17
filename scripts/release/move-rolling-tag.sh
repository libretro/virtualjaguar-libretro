#!/usr/bin/env bash
# Point a rolling tag at a commit: move it when it exists, create it when it
# does not (the first run of a lane).
# Usage: REPO=owner/name bash scripts/release/move-rolling-tag.sh <tag> <sha>
# Needs gh with a token that may write contents (GH_TOKEN).
#
# The lookup decides which of the two it is, so a failure is reported for what
# it was.  An existing tag that cannot be moved is never followed by a create
# (that would only add "Reference already exists" on top of the real error),
# and the advice to rename the lane's tag is given only when the name itself
# is refused.
#
# A tag name burned by a deleted immutable release is refused with the same
# text an ordinary tag ruleset gives ("Repository rule violations found ...
# Cannot create ref due to creations being restricted"), so the text alone
# does not say which it is.  The rulesets that target tags do: a burned name
# is refused with none (a hidden rule of GitHub's), a ruleset block has one.
set -euo pipefail
tag=${1:?tag}
sha=${2:?commit sha}
repo=${REPO:?REPO (owner/name)}

err=$(mktemp)
trap 'rm -f "$err"' EXIT

# One line for the annotation: a ::error:: has to be a single line.
reason() { tr '\n' ' ' < "${1:-$err}" | sed 's/[[:space:]]\{1,\}/ /g; s/ $//'; }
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

RENAME="Give this lane a new tag name (TAG in the nightly job's env; docs/release-process.md, 'Immutable releases')."
if grep -qi 'used by an immutable release' "$err"; then
  fail "Tag name '$tag' is refused" \
    "GitHub refuses to create the tag '$tag': $(reason). The name was used by an immutable release that was deleted, and it cannot be used again. $RENAME"
fi
if grep -Eqi 'creations being restricted|rule violation' "$err"; then
  answer=$(reason)
  # The create's answer stays in $err (fail prints it); the lookup has its own files.
  rules=$(mktemp); rules_err=$(mktemp)
  trap 'rm -f "$err" "$rules" "$rules_err"' EXIT
  if gh api "repos/$repo/rulesets?targets=tag&includes_parents=true" \
      --jq '.[] | select(.enforcement == "active") | .name' > "$rules" 2> "$rules_err"; then
    if [ -s "$rules" ]; then
      names=$(sed "s/.*/'&'/" "$rules" | paste -sd, - | sed 's/,/, /g')
      fail "Tag '$tag' is blocked by a ruleset" \
        "A repository rule refuses to create the tag '$tag': $answer. Active tag rulesets for this repository: $names. Check whether one of them covers '$tag' (Settings > Rules > Rulesets, and the organization's). Nothing was published."
    fi
    MSG="GitHub refuses to create the tag '$tag': $answer."
    MSG="$MSG No active ruleset targets tags in this repository or its organization, which is how GitHub refuses a tag name whose immutable release was deleted."
    fail "Tag name '$tag' is refused" "$MSG $RENAME"
  fi
  fail "Cannot create tag '$tag'" \
    "A repository rule refuses to create the tag '$tag': $answer. The tag rulesets could not be read ($(reason "$rules_err")), so it is not known which rule. Check the tag rulesets (Settings > Rules > Rulesets, and the organization's); if none covers '$tag', the name may have been used by a deleted immutable release (docs/release-process.md, 'Immutable releases'). Nothing was published."
fi
fail "Cannot create tag '$tag'" \
  "The tag '$tag' does not exist and could not be created at $sha: $(reason). Nothing was published."
