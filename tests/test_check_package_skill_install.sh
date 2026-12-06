#!/bin/sh
set -eu

# Self-test for bin/check-package-skill-install. Each case replays a synthetic
# package install, so the check's assertion is exercised without makepkg or a
# compiled binary and never touches a real HOME.
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
CHECKER="$ROOT/bin/check-package-skill-install"
. "$ROOT/tests/checker_test_support.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

failures=0

populate_root() {
    root=$1
    mkdir -p "$root/pkgbuild" "$root/build"
    cp "$ROOT/pkgbuild/PKGBUILD" "$root/pkgbuild/PKGBUILD"
    cp "$ROOT/pkgbuild/omacards.svg" "$ROOT/pkgbuild/omacards.desktop" \
        "$root/pkgbuild/"
    cp "$ROOT/LICENSE" "$root/LICENSE"
    : > "$root/build/omacards"
    chmod +x "$root/build/omacards"
}

present="$tmp/present"
make_root "$present"
check_case package_install_stays_in_pkgdir 0 \
    'Package install stays inside pkgdir' "$present"

home_write="$tmp/home-write"
make_root "$home_write"
sed -i 's|^package() {$|package() {\n  install -Dm644 LICENSE "$HOME/omacards-license"|' \
    "$home_write/pkgbuild/PKGBUILD"
check_case package_install_touches_home 1 \
    'Package install wrote into HOME' "$home_write"

missing="$tmp/missing"
make_root "$missing"
sed -i '/usr\/bin\/omacards/d' "$missing/pkgbuild/PKGBUILD"
check_case package_install_missing_binary 1 \
    'Package install did not create usr/bin/omacards' "$missing"

# /bin/sh is bash on some hosts, which hides the CI failure where it is dash.
# A marker bash on PATH makes the replay interpreter observable everywhere:
# the PKGBUILD uses bash arrays, so the replay must reach bash to succeed.
shim="$tmp/bash-shim"
mkdir -p "$shim"
real_bash=$(command -v bash)
cat > "$shim/bash" <<EOF
#!/bin/sh
printf 'PKGBUILD replay shell: bash\n'
exec "$real_bash" "\$@"
EOF
chmod +x "$shim/bash"

bash_replay="$tmp/bash_replay"
make_root "$bash_replay"
saved_path=$PATH
PATH="$shim:$PATH"
check_case package_install_replay_uses_bash 0 \
    'PKGBUILD replay shell: bash' "$bash_replay"
PATH="$saved_path"

if [ "$failures" -ne 0 ]; then
    printf '%s check-package-skill-install case(s) failed\n' "$failures"
    exit 1
fi
printf 'check-package-skill-install self-test passed\n'
