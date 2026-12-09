#!/usr/bin/env bash
#
# Hermetic tests for which issue scripts/pr-link-issue.sh picks from a PR body.
#
#   bash test/scripts/test_pr_link_issue.sh
#
# A fake `gh` on PATH serves the body and records the issue number the script
# goes on to look up, then fails that lookup so nothing is ever linked.
# Nothing talks to GitHub.
set -u
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
SCRIPT="$ROOT/scripts/pr-link-issue.sh"
T=$(mktemp -d 2>/dev/null || mktemp -d -t vjlink); trap 'command rm -rf "$T"' EXIT
PASS=0; FAIL=0

mkdir -p "$T/bin"
cat > "$T/bin/gh" <<'EOF'
#!/usr/bin/env bash
# Fake gh: just enough of `pr view` and `api` for pr-link-issue.sh.
case "$1 $2" in
   "pr view")
      case "$*" in
         *closingIssuesReferences*) echo "" ;;
         *"--json body"*) cat "$FAKE_BODY" ;;
      esac ;;
   "api repos/"*)
      printf '%s\n' "${2##*/}" > "$FAKE_LOG"
      exit 1 ;;
   *) echo "fake gh: unexpected: $*" >&2; exit 1 ;;
esac
EOF
chmod +x "$T/bin/gh"
export PATH="$T/bin:$PATH" FAKE_BODY="$T/body.md" FAKE_LOG="$T/looked-up"

# picks <name> <wanted issue, or "none"> <body>
picks() {
   printf '%s\n' "$3" > "$FAKE_BODY"; command rm -f "$FAKE_LOG"
   bash "$SCRIPT" 1 --repo o/r >/dev/null 2>&1; rc=$?
   got=none; [ -f "$FAKE_LOG" ] && got=$(cat "$FAKE_LOG")
   if [ "$got" = "$2" ] && { [ "$2" != none ] || [ "$rc" = 2 ]; }; then
      PASS=$((PASS + 1)); printf '  ok   %s\n' "$1"
   else
      FAIL=$((FAIL + 1)); printf '  FAIL %s (picked %s, exit %s, wanted %s)\n' "$1" "$got" "$rc" "$2"
   fi
}

picks "hotfix #N is not a Fixes tag (#1267)" 236 \
"Fixes the findings Qodo raised on the master hotfix #1263.

Refs #236"
picks "prefix #N alone is no tag (exit 2)" none "Adds a prefix #5 to the names."
picks "hyphenated hot-fix #N is not a Fixes tag" 21 "Follows the hot-fix #20.
Refs #21"
picks "keyword at the start of a later line" 6 "Summary first.
Closes #6"
picks "Fixes #N" 12 "Fixes #12"
picks "keyword at the start of the body" 9 "Refs #9 and more"
picks "keyword after punctuation" 7 "Small change (closes #7)."
picks "keywords are case-insensitive" 8 "RESOLVES #8"
picks "link-issue tag wins over a keyword" 4 "Fixes #3
<!-- link-issue: #4 -->"
picks "a keyword inside a code span is a sample" 2 'Write `Fixes #1` to link. Refs #2'

printf '\n%d passed, %d failed\n' "$PASS" "$FAIL"
[ "$FAIL" = 0 ]
