#!/bin/sh
set -eu

# Self-test for bin/build-jobs: the override is validated, and the default is
# the machine CPU count rather than a hard-coded number.
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
JOBS="$ROOT/bin/build-jobs"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

failures=0

expect_output() {
    name=$1
    want=$2
    shift 2
    if got=$("$JOBS" "$@" 2>&1); then
        status=0
    else
        status=$?
    fi
    if [ "$status" -eq 0 ] && [ "$got" = "$want" ]; then
        printf 'PASS %s\n' "$name"
    else
        printf 'FAIL %s: exit %s, output %s\n' "$name" "$status" "$got"
        failures=$((failures + 1))
    fi
}

expect_failure() {
    name=$1
    want_message=$2
    shift 2
    if got=$("$JOBS" "$@" 2>&1); then
        status=0
    else
        status=$?
    fi
    case $got in
        *"$want_message"*) matched=1 ;;
        *) matched=0 ;;
    esac
    if [ "$status" -eq 2 ] && [ "$matched" -eq 1 ]; then
        printf 'PASS %s\n' "$name"
    else
        printf 'FAIL %s: exit %s, output %s\n' "$name" "$status" "$got"
        failures=$((failures + 1))
    fi
}

OMACARDS_BUILD_JOBS=4 expect_output override_four 4
OMACARDS_BUILD_JOBS=1 expect_output override_one 1
OMACARDS_BUILD_JOBS=12 expect_output override_twelve 12
OMACARDS_BUILD_JOBS=0 expect_failure zero_rejected 'must be a positive integer'
OMACARDS_BUILD_JOBS=abc expect_failure text_rejected 'must be a positive integer'
OMACARDS_BUILD_JOBS= expect_output empty_override_uses_default "$(nproc)"

if [ "$failures" -ne 0 ]; then
    printf '%s build-jobs case(s) failed\n' "$failures"
    exit 1
fi
printf 'build-jobs self-test passed\n'
