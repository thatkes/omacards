#!/bin/sh
set -eu

# Self-test for bin/check-cli-contract. Fixtures hold the wrapper resource and
# both consumers; removing the resource entry or a consumer's resource read one
# at a time proves each direction is checked.
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
CHECKER="$ROOT/bin/check-cli-contract"
. "$ROOT/tests/checker_test_support.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

failures=0

populate_root() {
    root=$1
    mkdir -p "$root/src" "$root/tests"
    cat > "$root/src/cli-wrappers.txt" <<'EOF'
# Frozen wrapper text.
read_scheduling=Cannot read scheduling state: %1
record_rating=Cannot record rating: %1
EOF
    cat > "$root/src/cli.cpp" <<'EOF'
void report() {
    const QHash<QString, QString> wrappers = readCliWrappers(":/cli-wrappers.txt");
    fail(wrappers.value("read_scheduling").arg(error));
    fail(wrappers.value("record_rating").arg(error));
}
EOF
    cat > "$root/tests/test_cli.cpp" <<'EOF'
void testWrappers() {
    QVERIFY(QFile::exists(":/cli-wrappers.txt"));
    QVERIFY(message.startsWith(wrapperPrefix("read_scheduling")));
    QVERIFY(message.startsWith(wrapperPrefix("record_rating")));
}
EOF
}

matching="$tmp/matching"
make_root "$matching"
check_case cli_contract_fixture_pass 0 '' "$matching"

missing_entry="$tmp/missing-entry"
make_root "$missing_entry"
sed '/^read_scheduling=/d' "$missing_entry/src/cli-wrappers.txt" > "$tmp/wrappers.txt"
mv "$tmp/wrappers.txt" "$missing_entry/src/cli-wrappers.txt"
check_case missing_wrapper_entry_reported 1 \
    'Missing read_scheduling=Cannot read scheduling state: %1 in src/cli-wrappers.txt' \
    "$missing_entry"

source_literal="$tmp/source-literal"
make_root "$source_literal"
sed '/:\/cli-wrappers.txt/d' "$source_literal/src/cli.cpp" > "$tmp/source.cpp"
mv "$tmp/source.cpp" "$source_literal/src/cli.cpp"
check_case source_consumer_missing_reported 1 \
    'Missing :/cli-wrappers.txt in src/cli.cpp' \
    "$source_literal"

test_pin="$tmp/test-pin"
make_root "$test_pin"
sed '/record_rating/d' "$test_pin/tests/test_cli.cpp" > "$tmp/test.cpp"
mv "$tmp/test.cpp" "$test_pin/tests/test_cli.cpp"
check_case test_consumer_missing_reported 1 \
    'Missing record_rating in tests/test_cli.cpp' \
    "$test_pin"

if [ "$failures" -ne 0 ]; then
    printf '%s check-cli-contract case(s) failed\n' "$failures"
    exit 1
fi
printf 'check-cli-contract self-test passed\n'
