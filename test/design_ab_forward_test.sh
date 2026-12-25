#!/bin/sh
set -eu

runner=$1
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
work=$(mktemp -d "${TMPDIR:-/tmp}/pulp-design-ab-forward.XXXXXX")
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/bin"
cp "$runner" "$work/bin/pulp-design-ab"
runner="$work/bin/pulp-design-ab"

cat > "$work/vellum-design-ab" <<'STUB'
#!/bin/sh
printf '%s\n' "$@" > "$VELLUM_DESIGN_AB_ARGV"
exit 17
STUB
chmod +x "$work/vellum-design-ab"

status=0
VELLUM_DESIGN_AB_ARGV="$work/argv" PATH="$work/missing:$work:/usr/bin:/bin" \
    "$runner" reference.png ours.png --fail-below 0.85 || status=$?
[ "$status" = 17 ] || { echo "forwarder returned $status, expected 17" >&2; exit 1; }
cat > "$work/expected" <<'EOF'
reference.png
ours.png
--fail-below
0.85
EOF
cmp -s "$work/argv" "$work/expected" || {
    echo "forwarded arguments differ" >&2
    exit 1
}

status=0
env -u PULP_DESIGN_AB -u PATH "$runner" reference.png ours.png \
    >"$work/out" 2>&1 || status=$?
[ "$status" = 2 ] || { echo "missing runner returned $status, expected 2" >&2; exit 1; }
grep -q "installed Vellum design A/B runner was not found" "$work/out" || {
    echo "missing runner refusal absent" >&2
    exit 1
}

quoted_dir="$work/quote'dir"
mkdir -p "$quoted_dir"
cat > "$quoted_dir/vellum-design-ab" <<'STUB'
#!/bin/sh
printf '%s\n' "$@" > "$VELLUM_DESIGN_AB_ARGV"
exit 19
STUB
chmod +x "$quoted_dir/vellum-design-ab"
status=0
VELLUM_DESIGN_AB_ARGV="$work/quoted-argv" \
    PULP_DESIGN_AB="$quoted_dir/vellum-design-ab" "$runner" "a'b.png" ours.png || status=$?
[ "$status" = 19 ] || { echo "quoted runner returned $status, expected 19" >&2; exit 1; }
grep -qx "a'b.png" "$work/quoted-argv" || {
    echo "quoted argument was not forwarded" >&2
    exit 1
}

version=$(sed -n 's/^ *"tag": *"v\([0-9][^"]*\)".*/\1/p' "$REPO_ROOT/pulp.lock")
[ -n "$version" ] || { echo "pulp.lock names no Vellum tag" >&2; exit 1; }
bundle="$(dirname "$runner")/../share/pulp/vellum-sdk/$version/sdk/bin"
mkdir -p "$bundle"
cat > "$bundle/vellum-design-ab" <<'STUB'
#!/bin/sh
printf '%s\n' "$@" > "$VELLUM_DESIGN_AB_ARGV"
exit 23
STUB
chmod +x "$bundle/vellum-design-ab"
status=0
VELLUM_DESIGN_AB_ARGV="$work/bundled-argv" PATH=/usr/bin:/bin \
    "$runner" reference.png ours.png || status=$?
[ "$status" = 23 ] || { echo "bundled runner returned $status, expected 23" >&2; exit 1; }
grep -qx "reference.png" "$work/bundled-argv" || {
    echo "bundled runner did not receive arguments" >&2
    exit 1
}
echo "PASS: design A/B forwarding, quoting, bundled fallback and missing-runner refusal"
