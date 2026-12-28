#!/usr/bin/env bash
# install.sh installs a download only when it has the checksum its release
# lists. No network: curl serves local files. install.ps1 has its own test,
# test_installer_checksums.ps1, run by windows-installer.yml.
set -uo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
failures=0
mkdir -p "$work/bin" "$work/payload"
printf '#!/bin/sh\necho 0.0.0-test\n' > "$work/payload/pulp"; chmod +x "$work/payload/pulp"
tar -czf "$work/archive" -C "$work/payload" pulp
sha=$(shasum -a 256 < "$work/archive"); sha=${sha%% *}

cat > "$work/bin/uname" <<'EOF'
#!/bin/sh
[ "${1:-}" = "-m" ] && echo x86_64 || echo Linux
EOF
cat > "$work/bin/curl" <<'EOF'
#!/bin/sh
output=
while [ "$#" -gt 0 ]; do
    [ "$1" = "-o" ] && { shift; output="$1"; }
    url="$1"; shift
done
case "$url" in
    */SHA256SUMS)
        [ "$SUMS_STATUS_MOCK" != 000 ] || exit 6
        cp "$SUMS_MOCK" "$output"; printf %s "$SUMS_STATUS_MOCK" ;;
    *) cp "$ARCHIVE_MOCK" "$output" ;;
esac
EOF
chmod +x "$work/bin/uname" "$work/bin/curl"
# Nothing here may open a file on the desktop of whoever runs the test.
for opener in open xdg-open; do
    printf '#!/bin/sh\necho "%s $*" >> "%s"\nexit 1\n' "$opener" "$work/opened" > "$work/bin/$opener"
    chmod +x "$work/bin/$opener"
done
export PATH="$work/bin:$PATH"

# check NAME EXPECTED(installed|refused) MESSAGE OUTPUT DIR
check() {
    local result=refused
    [ -n "$(find "$5" -type f 2>/dev/null | head -1)" ] && result=installed
    if [ "$result" = "$2" ] && grep -q "$3" "$4"; then echo "  PASS  $1"; return; fi
    echo "  FAIL  $1: $result, wanted $2 and '$3'"; sed 's/^/        /' "$4"; failures=$((failures + 1))
}

# scenario NAME STATUS SUMS_LINE ALLOW EXPECTED MESSAGE
sh_scenario() {
    local dir="$work/sh-$RANDOM"; mkdir -p "$dir"
    printf '%s\n' "$3" > "$work/sums"
    env HOME="$dir" SUMS_MOCK="$work/sums" SUMS_STATUS_MOCK="$2" \
        ARCHIVE_MOCK="$work/archive" PULP_ALLOW_UNVERIFIED="$4" PULP_VERSION=0.0.0-test \
        PULP_SKIP_SDK_INSTALL=1 PULP_NO_MODIFY_PATH=1 PULP_INSTALL_DIR="$dir/pulp" \
        sh "$root/tools/install/install.sh" > "$dir/out" 2>&1
    check "install.sh: $1" "$5" "$6" "$dir/out" "$dir/pulp"
}
wrong=$(printf '%064d' 0)
cases() {
    "$1" "right checksum" 200 "$2  $3" 0 installed "Checksum verified"
    "$1" "wrong checksum" 200 "$wrong  $3" 0 refused "is wrong"
    "$1" "wrong checksum with the option for old releases" 200 "$wrong  $3" 1 refused "is wrong"
    "$1" "no entry for the archive" 200 "$2  other-$3" 0 refused "does not list"
    "$1" "no checksum file" 404 "" 0 refused "no SHA256SUMS file"
    "$1" "no checksum file, allowed" 404 "" 1 installed "without a check"
    "$1" "checksum file cannot be fetched" 503 "" 1 refused "ould not download SHA256SUMS"
}
cases sh_scenario "$sha" pulp-linux-x64.tar.gz
sh_scenario "no connection" 000 "" 1 refused "ould not download SHA256SUMS"

if [ -s "$work/opened" ]; then
    echo "  FAIL  the installer handed a file to the desktop: $(cat "$work/opened")"; failures=$((failures + 1))
fi
echo "$failures failed"
[ "$failures" = 0 ]
