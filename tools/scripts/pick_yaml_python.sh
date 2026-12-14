# pick_yaml_python.sh: choose the interpreter gates.sh and the pre-push hook use
# when PYTHON is not set. Sourced, never run.
#
# Several checkers import PyYAML. The first python3 on PATH may lack it (a
# Homebrew python newer than the one pip packages were installed for), so the
# checks fail on ModuleNotFoundError. This prints the first of PATH's python3
# and a short fixed list of well-known locations that imports yaml; when none
# does, it prints the first usable python3 so the yaml-dependent checks report
# NOT CHECKED. It never installs anything.
# PULP_PYTHON_CANDIDATES (space separated) replaces the fixed list, for tests.
pulp_pick_yaml_python() {
    local first="" cand
    local list="${PULP_PYTHON_CANDIDATES:-}"
    if [ -z "$list" ]; then
        list="$(command -v python3 2>/dev/null || true) /usr/local/bin/python3 /opt/homebrew/bin/python3 $(ls /opt/homebrew/bin/python3.* 2>/dev/null | sort -rV | tr '\n' ' ') /usr/bin/python3"
    fi
    for cand in $list; do
        [ -x "$cand" ] || continue
        [ -n "$first" ] || first="$cand"
        if "$cand" -c "import yaml" >/dev/null 2>&1; then
            printf '%s\n' "$cand"
            return 0
        fi
    done
    printf '%s\n' "${first:-python3}"
}
