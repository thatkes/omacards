#!/bin/sh
set -eu

# Self-test for bin/check-ledger-triage-brief. Fixtures drive both the ledger
# and the labelled-issue list, so no network call or real ledger is involved.
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
CHECKER="$ROOT/bin/check-ledger-triage-brief"
. "$ROOT/tests/checker_test_support.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

failures=0

cat > "$tmp/ledger.md" <<'EOF'
<!-- ledger-current-ids-start -->
| id | state | worktree | merged at / reason |
| --- | --- | --- | --- |
| #10 | `deferred: user decision` | — | a brief exists | 
| #11 | `needs-triage` | — | a brief exists |
| #12 | `deferred: complicated` | — | no brief |
| #13 | `queued` | — | ready to work |
| #14 | `running` | — | in flight |
| #15 | `merged` | — | landed |
| #16 | `deferred: awaiting recon` | — | not labelled |
<!-- ledger-current-ids-end -->
EOF
printf '10 brief\n11 brief\n12 no-brief\n13 brief\n14 brief\n15 brief\n' > "$tmp/triage.txt"

expect_result deferred_row_with_brief_fails 1 \
    'ERROR #10: row says deferred: user decision but the issue has ready-for-agent and a triage Agent Brief' \
    'MISMATCH' --ledger "$tmp/ledger.md" --triage-file "$tmp/triage.txt"
assert_has needs_triage_row_with_brief '#11: row says needs-triage' "$last_output"

sed '/#10 /d' "$tmp/ledger.md" > "$tmp/without-deferred.md"
expect_result only_needs_triage_flagged 1 'ERROR #11:' 'ERROR #10:' \
    --ledger "$tmp/without-deferred.md" --triage-file "$tmp/triage.txt"

sed '/#11 /d' "$tmp/without-deferred.md" > "$tmp/clean.md"
expect_result queued_and_no_brief_rows_pass 0 'LEDGER TRIAGE OK' 'ERROR' \
    --ledger "$tmp/clean.md" --triage-file "$tmp/triage.txt"

grep -v 'ledger-current-ids-start' "$tmp/clean.md" > "$tmp/no-start.md"
expect_result missing_start_marker_fails 1 'malformed ledger' 'LEDGER TRIAGE OK' \
    --ledger "$tmp/no-start.md" --triage-file "$tmp/triage.txt"

if [ "$failures" -ne 0 ]; then
    printf '%s check-ledger-triage-brief case(s) failed\n' "$failures"
    exit 1
fi
printf 'check-ledger-triage-brief self-test passed\n'
