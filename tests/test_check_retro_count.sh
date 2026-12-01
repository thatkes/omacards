#!/bin/sh
set -eu

# Self-test for bin/check-retro-count. Fixtures supply the session export and
# the ledger line, so the gate is exercised without a network call.
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
CHECKER="$ROOT/bin/check-retro-count"
. "$ROOT/tests/checker_test_support.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

failures=0

write_ledger() {
    printf 'Subagent retros: %s\n' "$1" > "$tmp/ledger.md"
}

seq 1 20 | sed 's/^/session-/' > "$tmp/twenty"
write_ledger '4 of 20'
expect_result at_threshold_passes 0 'RETRO OK: 4 of 20 sessions, required 4' 'RETRO SHORT' \
    --ledger "$tmp/ledger.md" --sessions "$tmp/twenty"

write_ledger '3 of 20'
expect_result below_threshold_fails 1 'RETRO SHORT: 3 of 20 sessions, required 4 (ceil(20 / 5))' \
    'RETRO OK' --ledger "$tmp/ledger.md" --sessions "$tmp/twenty"

write_ledger '5 of 20'
expect_result above_threshold_passes 0 'RETRO OK: 5 of 20 sessions, required 4' 'RETRO SHORT' \
    --ledger "$tmp/ledger.md" --sessions "$tmp/twenty"

# Five sessions need one retro; one session with one retro passes.
seq 1 5 | sed 's/^/session-/' > "$tmp/five"
write_ledger '1 of 5'
expect_result five_sessions_pass_with_one 0 'RETRO OK: 1 of 5 sessions, required 1' 'RETRO SHORT' \
    --ledger "$tmp/ledger.md" --sessions "$tmp/five"
write_ledger '0 of 5'
expect_result five_sessions_need_one 1 'RETRO SHORT: 0 of 5 sessions, required 1' 'RETRO OK' \
    --ledger "$tmp/ledger.md" --sessions "$tmp/five"
write_ledger '1 of 1'
printf 'session-only\n' > "$tmp/one"
expect_result one_session_one_retro_passes 0 'RETRO OK: 1 of 1 sessions, required 1' 'RETRO SHORT' \
    --ledger "$tmp/ledger.md" --sessions "$tmp/one"

# A repeated id is one session; blank lines and comments are not sessions.
printf 'a\nb\na\n\n# chief session\nb\n' > "$tmp/dupes"
write_ledger '1 of 2'
expect_result duplicate_ids_collapse 0 'RETRO OK: 1 of 2 sessions, required 1' 'RETRO SHORT' \
    --ledger "$tmp/ledger.md" --sessions "$tmp/dupes"

write_ledger '4 of 21'
expect_result ledger_count_mismatch_fails 1 'RETRO COUNT MISMATCH: ledger records 21 sessions, export lists 20' \
    'RETRO OK' --ledger "$tmp/ledger.md" --sessions "$tmp/twenty"

printf 'No retro line in this ledger.\n' > "$tmp/noline.md"
expect_result missing_ledger_line_fails 1 'RETRO LEDGER MISSING' 'RETRO OK' \
    --ledger "$tmp/noline.md" --sessions "$tmp/twenty"

printf 'Subagent retros: several\n' > "$tmp/badline.md"
expect_result malformed_ledger_line_fails 1 'RETRO LEDGER MALFORMED' 'RETRO OK' \
    --ledger "$tmp/badline.md" --sessions "$tmp/twenty"

# A session-free wave needs no retro.
: > "$tmp/empty"
write_ledger '0 of 0'
expect_result no_sessions_needs_no_retro 0 'RETRO OK: 0 of 0 sessions, required 0' 'RETRO SHORT' \
    --ledger "$tmp/ledger.md" --sessions "$tmp/empty"

expect_result missing_export_fails 1 'ERROR no such file' 'RETRO OK' \
    --ledger "$tmp/ledger.md" --sessions "$tmp/absent"

expect_result sessions_flag_is_required 2 'Usage: check-retro-count' 'RETRO OK' \
    --ledger "$tmp/ledger.md"

if [ "$failures" -ne 0 ]; then
    printf '%s check-retro-count case(s) failed\n' "$failures"
    exit 1
fi
printf 'check-retro-count self-test passed\n'
