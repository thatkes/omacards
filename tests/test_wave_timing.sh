#!/bin/sh
set -eu

# Self-test for bin/wave-timing. A fixture ledger supplies the timing rows, so
# window, totals and chain waits are checked without live tracker data.
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
CHECKER="$ROOT/bin/wave-timing"
. "$ROOT/tests/checker_test_support.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

failures=0

cat > "$tmp/ledger.md" <<'EOF'
Preamble outside the timing markers.
<!-- wave-timing-start -->
| id | chain | dispatched | finished | merged |
| --- | --- | --- | --- | --- |
| #46 | math/1 | 16:36:04 | 16:40:28 | 16:47:38 |
| #45 | math/2 | 16:53:13 | 16:59:30 | 16:59:36 |
| #44 | math/3 | 17:00:57 | 17:04:06 | 17:04:12 |
| #77 | - | 16:29:21 | 16:35:52 | 16:36:28 |
<!-- wave-timing-end -->
Rows outside the markers are ignored:
| #999 | - | 00:00:00 | 00:00:01 | 00:00:02 |
EOF

expect_result window_and_totals 0 'WAVE window 16:29:21..17:04:12 (2091s)' \
    '' --ledger "$tmp/ledger.md"
assert_has agent_total 'AGENT total 1221s' "$last_output"
assert_has merge_lag_total 'MERGE_LAG total 478s' "$last_output"

# Rows arrive out of chain order, so the checker must sort by chain/order
# before comparing a link with its predecessor.
expect_result chain_breach_is_reported 0 \
    'CHAIN math #45 waited 335s after #46 merged (threshold 120s)' \
    '' --ledger "$tmp/ledger.md"
assert_lacks short_chain_wait_is_quiet 'CHAIN math #44' "$last_output"
expect_result check_mode_flags_breach 1 \
    'CHAIN math #45 waited 335s after #46 merged (threshold 120s)' \
    '' --ledger "$tmp/ledger.md" --check
expect_result raised_threshold_passes_check 0 'WAVE window 16:29:21..17:04:12' \
    'CHAIN' --ledger "$tmp/ledger.md" --check --threshold 400
expect_result lowered_threshold_reports_both_links 0 \
    'CHAIN math #44 waited 81s after #45 merged (threshold 60s)' \
    '' --ledger "$tmp/ledger.md" --threshold 60

cat > "$tmp/gaps.md" <<'EOF'
<!-- wave-timing-start -->
| id | chain | dispatched | finished | merged |
| --- | --- | --- | --- | --- |
| #1 | - | 10:00:00 | 10:00:10 | - |
| #2 | - | 10:01:00 | - | - |
<!-- wave-timing-end -->
EOF
expect_result missing_times_are_skipped 0 'WAVE window 10:00:00..10:01:00 (60s)' \
    '' --ledger "$tmp/gaps.md"
assert_has missing_times_agent_total 'AGENT total 10s' "$last_output"
assert_has missing_times_merge_lag 'MERGE_LAG total 0s' "$last_output"

sed 's/16:36:04/99:36:04/' "$tmp/ledger.md" > "$tmp/bad-time.md"
expect_result malformed_time_fails 1 'malformed wave timing' 'WAVE window' \
    --ledger "$tmp/bad-time.md"

grep -v 'wave-timing-start' "$tmp/ledger.md" > "$tmp/no-start.md"
expect_result missing_start_marker_fails 1 'malformed wave timing' 'WAVE window' \
    --ledger "$tmp/no-start.md"

# Idle reporting: the label block names why a stretch had no implementer.
cat > "$tmp/idle.md" <<'EOF'
<!-- wave-timing-start -->
| id | chain | dispatched | finished | merged |
| --- | --- | --- | --- | --- |
| #1 | - | 10:00:00 | 10:05:00 | 10:05:10 |
| #2 | - | 10:15:00 | 10:20:00 | 10:20:10 |
<!-- wave-timing-end -->
<!-- wave-idle-start -->
| from | to | reason |
| 10:05:00 | 10:15:00 | backstop |
<!-- wave-idle-end -->
EOF
expect_result idle_gap_is_reported 0 'IDLE 10:05:00..10:14:59 (600s) reason backstop' '' \
    --ledger "$tmp/idle.md"
assert_has idle_total 'IDLE_TOTAL 600s' "$last_output"
assert_has idle_long 'IDLE_LONG 1 over 300s' "$last_output"
expect_result check_idle_flags_gap 1 'IDLE 10:05:00..10:14:59 (600s) reason backstop' '' \
    --ledger "$tmp/idle.md" --check-idle
expect_result raised_idle_threshold_passes 0 'IDLE_LONG 0 over 900s' 'IDLE 10:05' \
    --ledger "$tmp/idle.md" --check-idle --idle-threshold 900
assert_has idle_total_kept 'IDLE_TOTAL 600s' "$last_output"

# Without labels the stretch is still reported, as unlabelled.
sed '/wave-idle-start/,$d' "$tmp/idle.md" > "$tmp/unlabelled.md"
expect_result unlabelled_gap_is_reported 0 'reason unlabelled' 'reason backstop' \
    --ledger "$tmp/unlabelled.md"

# Overlapping busy spans leave no gap, so the check passes.
cat > "$tmp/busy.md" <<'EOF'
<!-- wave-timing-start -->
| id | chain | dispatched | finished | merged |
| --- | --- | --- | --- | --- |
| #1 | - | 10:00:00 | 10:10:00 | 10:10:10 |
| #2 | - | 10:05:00 | 10:20:00 | 10:20:10 |
<!-- wave-timing-end -->
EOF
expect_result no_idle_gap_passes 0 'IDLE_LONG 0 over 300s' 'reason' \
    --ledger "$tmp/busy.md" --check-idle
assert_has no_gap_total 'IDLE_TOTAL 0s' "$last_output"

# The existing chain report keeps its shape next to the idle lines.
expect_result idle_fixture_keeps_chain_report 0 'CHAIN math #45 waited 335s' '' \
    --ledger "$tmp/ledger.md"

cat > "$tmp/bad-reason.md" <<'EOF'
<!-- wave-timing-start -->
| id | chain | dispatched | finished | merged |
| --- | --- | --- | --- | --- |
| #1 | - | 10:00:00 | 10:05:00 | 10:05:10 |
<!-- wave-timing-end -->
<!-- wave-idle-start -->
| from | to | reason |
| 10:05:00 | 10:15:00 | lunch |
<!-- wave-idle-end -->
EOF
expect_result unknown_idle_reason_fails 1 'malformed wave idle section' 'IDLE_TOTAL' \
    --ledger "$tmp/bad-reason.md"

grep -v 'wave-idle-end' "$tmp/idle.md" > "$tmp/unclosed.md"
expect_result unclosed_idle_markers_fail 1 'malformed wave idle section' 'IDLE_TOTAL' \
    --ledger "$tmp/unclosed.md"

expect_result non_numeric_idle_threshold_fails 2 'Usage: wave-timing' 'IDLE_TOTAL' \
    --ledger "$tmp/idle.md" --idle-threshold soon

if [ "$failures" -ne 0 ]; then
    printf '%s wave-timing case(s) failed\n' "$failures"
    exit 1
fi
printf 'wave-timing self-test passed\n'
