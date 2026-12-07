#!/bin/sh
set -eu

# Self-test for bin/check-commit-leakage.
# Each case writes a synthetic message and asserts the exit status and a
# distinctive part of the checker's output.
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
CHECKER="$ROOT/bin/check-commit-leakage"
. "$ROOT/tests/checker_test_support.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

failures=0

write_message() {
    printf '%s\n' "$2" > "$1"
}

check_file() {
    name=$1
    want_status=$2
    want_text=$3
    message_file=$4
    set +e
    output="$("$CHECKER" "$message_file" 2>&1)"
    got_status=$?
    set -e
    expect_result "$name" "$want_status" "$want_text" "$got_status" "$output"
}

check_stdin() {
    name=$1
    want_status=$2
    want_text=$3
    input=$4
    set +e
    output="$(printf '%s\n' "$input" | "$CHECKER" --stdin 2>&1)"
    got_status=$?
    set -e
    expect_result "$name" "$want_status" "$want_text" "$got_status" "$output"
}

write_message "$tmp/clean.txt" 'fix: parse formula clozes and validate files

reasoning: formula clozes failed to parse
changes:
- handle nested braces in cloze markers
- add validate command

tests: ./bin/lint, ./bin/build, ./bin/test (462 passed, 0 failed)'
check_file clean_message_accepted 0 '' "$tmp/clean.txt"

write_message "$tmp/codebuff-trailer.txt" 'feat: add test mode and library browsing

tests: lint, build, and the full suite pass (456 tests, 18 suites).

🤖 Generated with Codebuff
Co-Authored-By: Codebuff <noreply@codebuff.com>'
check_file codebuff_trailer_rejected 1 'agent co-author trailer' "$tmp/codebuff-trailer.txt"

write_message "$tmp/generated-only.txt" 'fix: clarify study cards and home counts

🤖 Generated with Codebuff'
check_file generated_marker_rejected 1 'agent generation marker' "$tmp/generated-only.txt"

write_message "$tmp/human-coauthor.txt" 'fix: clarify study cards and home counts

Co-authored-by: Jane Doe <jane@example.com>'
check_file human_coauthor_accepted 0 '' "$tmp/human-coauthor.txt"

write_message "$tmp/claude-noreply.txt" 'fix: adjust import copy

Co-Authored-By: Claude <noreply@anthropic.com>'
check_file claude_noreply_rejected 1 'agent co-author trailer' "$tmp/claude-noreply.txt"

check_stdin stdin_clean_accepted 0 '' 'docs: update README

reasoning: clarify install step
changes:
- add missing command

tests: not run (docs-only)'

check_stdin stdin_leak_rejected 1 'agent generation marker' \
    'fix: tidy import

Generated with Cursor'

if [ "$failures" -ne 0 ]; then
    printf '%s check-commit-leakage case(s) failed\n' "$failures"
    exit 1
fi
printf 'check-commit-leakage self-test passed\n'
