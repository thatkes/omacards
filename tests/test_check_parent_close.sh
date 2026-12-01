#!/bin/sh
set -eu

# Self-test for bin/check-parent-close. Fixtures carry the parent's native
# sub-issue edges, so the check is exercised without a network call. The
# guessed-child case proves the check has no caller-supplied child list.
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
CHECKER="$ROOT/bin/check-parent-close"
. "$ROOT/tests/checker_test_support.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

failures=0

cat > "$tmp/closed.json" <<'EOF'
{"number": 167, "subIssues": {"totalCount": 6, "nodes": [
  {"number": 168, "state": "CLOSED"},
  {"number": 169, "state": "CLOSED"},
  {"number": 170, "state": "CLOSED"},
  {"number": 171, "state": "CLOSED"},
  {"number": 172, "state": "CLOSED"},
  {"number": 173, "state": "CLOSED"}
]}}
EOF
expect_result all_children_closed_passes 0 'PARENT OK #167: 6 children closed' 'PARENT OPEN' \
    167 --issue-file "$tmp/closed.json"

sed 's/{"number": 173, "state": "CLOSED"}/{"number": 173, "state": "OPEN"}/' \
    "$tmp/closed.json" > "$tmp/open.json"
expect_result one_open_child_fails 1 'PARENT OPEN #167: children still open: #173' 'PARENT OK' \
    167 --issue-file "$tmp/open.json"

sed 's/{"number": 171, "state": "CLOSED"}/{"number": 171, "state": "OPEN"}/; s/{"number": 173, "state": "CLOSED"}/{"number": 173, "state": "OPEN"}/' \
    "$tmp/closed.json" > "$tmp/two-open.json"
expect_result every_open_child_is_named 1 'children still open: #171 #173' 'PARENT OK' \
    167 --issue-file "$tmp/two-open.json"

cat > "$tmp/none.json" <<'EOF'
{"number": 170, "subIssues": {"totalCount": 0, "nodes": []}}
EOF
expect_result no_sub_issues_is_unverifiable 1 'PARENT UNVERIFIABLE #170' 'PARENT OK' \
    170 --issue-file "$tmp/none.json"

cat > "$tmp/array.json" <<'EOF'
{"number": 171, "subIssues": [{"number": 174, "state": "closed"}, {"number": 175, "state": "CLOSED"}]}
EOF
expect_result bare_array_fixture_passes 0 'PARENT OK #171: 2 children closed' 'PARENT OPEN' \
    171 --issue-file "$tmp/array.json"

# A caller cannot pass a child list: the option is unknown and the close guard
# keeps reading the tracker's own edges.
expect_result guessed_child_list_is_rejected 2 'Usage: check-parent-close' 'PARENT OK' \
    167 --children 168,169 --issue-file "$tmp/closed.json"

printf 'not json\n' > "$tmp/bad.json"
expect_result malformed_source_fails 1 'ERROR parent #172 source is not a JSON object' 'PARENT OK' \
    172 --issue-file "$tmp/bad.json"

expect_result missing_fixture_fails 1 'ERROR no such issue file' 'PARENT OK' \
    167 --issue-file "$tmp/does-not-exist.json"

expect_result non_numeric_parent_fails 2 'Usage: check-parent-close' 'PARENT OK' \
    parent-167 --issue-file "$tmp/closed.json"

if [ "$failures" -ne 0 ]; then
    printf '%s check-parent-close case(s) failed\n' "$failures"
    exit 1
fi
printf 'check-parent-close self-test passed\n'
