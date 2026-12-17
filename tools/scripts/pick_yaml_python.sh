# Choose the interpreter used by gates.sh and the pre-push hook. Sourced, never run.

PULP_GATE_PYTHON_REQUIREMENTS="${PULP_GATE_PYTHON_REQUIREMENTS:-$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)/gate_python_requirements.txt}"

pulp_gate_python_imports() {
    awk '
        /^[[:space:]]*#/ || /^[[:space:]]*$/ { next }
        { n=$1; sub(/[<>=!~;[].*/, "", n); if (tolower(n) == "pyyaml") n="yaml"; gsub(/-/, "_", n); printf "%s%s", sep, n; sep=", " }
    ' "$PULP_GATE_PYTHON_REQUIREMENTS"
}

pulp_gate_python_has_deps() {
    local cand="$1" imports
    [ -x "$cand" ] || return 1
    imports="$(pulp_gate_python_imports)"
    "$cand" -c "import sys; import ${imports}; sys.exit(sys.version_info < (3, 11))" >/dev/null 2>&1
}

pulp_gate_python_override() {
    if [[ "${PYTHON:-}" == */* ]]; then
        printf '%s\n' "$PYTHON"
    elif [ -n "${PYTHON:-}" ]; then
        command -v "$PYTHON" 2>/dev/null || true
    fi
}

pulp_pick_yaml_python() {
    local first="" cand imports
    local list="${PULP_PYTHON_CANDIDATES:-}"
    imports="$(pulp_gate_python_imports)"
    if [ -n "${PYTHON:-}" ]; then
        cand="$(pulp_gate_python_override)"
        if pulp_gate_python_has_deps "$cand"; then printf '%s\n' "$cand"; return 0; fi
        echo "gate Python warning: PYTHON=$PYTHON lacks declared gate dependencies (${imports}); selecting another interpreter" >&2
    fi
    if [ -z "$list" ]; then
        list="$(command -v python3 2>/dev/null || true) /usr/local/bin/python3 /opt/homebrew/bin/python3 $(ls /opt/homebrew/bin/python3.* 2>/dev/null | sort -rV | tr '\n' ' ')"
    fi
    local venv="${PULP_GATES_PYTHON_VENV:-$HOME/.local/share/pulp/gates-python}/bin/python3"
    if pulp_gate_python_has_deps "$venv"; then printf '%s\n' "$venv"; return 0; fi
    for cand in $list; do
        [ -x "$cand" ] || continue
        [ "$cand" = /usr/bin/python3 ] && continue
        [ -n "$first" ] || first="$cand"
        if pulp_gate_python_has_deps "$cand"; then printf '%s\n' "$cand"; return 0; fi
    done
    printf '%s\n' "${first:-python3}"
}

pulp_bootstrap_gate_python() {
    local target="${PULP_GATES_PYTHON_VENV:-$HOME/.local/share/pulp/gates-python}" base="" cand
    local list="${PULP_PYTHON_CANDIDATES:-}"
    [ -z "$list" ] && list="$(command -v python3 2>/dev/null || true) /opt/homebrew/bin/python3 /usr/local/bin/python3 $(ls /opt/homebrew/bin/python3.* 2>/dev/null | sort -rV | tr '\n' ' ')"
    # The override may need dependencies installed, but can still create the
    # venv. Keep its resolved path as one argument, including spaces.
    for cand in "$(pulp_gate_python_override)" $list; do
        if [ -x "$cand" ] && "$cand" -c 'import sys; raise SystemExit(sys.version_info < (3, 11))' >/dev/null 2>&1; then base="$cand"; break; fi
    done
    if [ -z "$base" ]; then echo "gate Python bootstrap: no Python 3.11+ interpreter is available" >&2; return 1; fi
    echo "gate Python bootstrap: creating $target with $base" >&2
    "$base" -m venv "$target" || return 1
    "$target/bin/python3" -m pip install -r "$PULP_GATE_PYTHON_REQUIREMENTS" || return 1
    echo "gate Python bootstrap: remove with rm -rf '$target'" >&2
}
