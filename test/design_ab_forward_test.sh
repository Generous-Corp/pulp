#!/bin/sh
set -eu

runner=$1
work=$(mktemp -d "${TMPDIR:-/tmp}/pulp-design-ab-forward.XXXXXX")
trap 'rm -rf "$work"' EXIT

cat > "$work/vellum-design-ab" <<'STUB'
#!/bin/sh
printf '%s\n' "$@" > "$VELLUM_DESIGN_AB_ARGV"
exit 17
STUB
chmod +x "$work/vellum-design-ab"

status=0
VELLUM_DESIGN_AB_ARGV="$work/argv" PATH="$work:/usr/bin:/bin" \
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
PULP_DESIGN_AB="$work/missing" PATH=/usr/bin:/bin "$runner" reference.png ours.png \
    >"$work/out" 2>&1 || status=$?
[ "$status" = 2 ] || { echo "missing runner returned $status, expected 2" >&2; exit 1; }
grep -q "installed Vellum design A/B runner was not found" "$work/out" || {
    echo "missing runner refusal absent" >&2
    exit 1
}
echo "PASS: design A/B arguments and exit status forward; missing runner refuses"
