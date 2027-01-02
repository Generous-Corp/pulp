#!/bin/bash
# Pulp CLI installer — one-liner install for macOS and Linux
#
# Usage:
#   curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh
#
# Or with options:
#   curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh -s -- --version 0.1.0
#
# Environment variables:
#   PULP_INSTALL_DIR  — install directory (default: ~/.pulp/bin)
#   PULP_VERSION      — version to install (default: latest)
#   PULP_SKIP_SDK_INSTALL=1 skips the SDK download.
#   PULP_NO_MODIFY_PATH — set to 1 to skip shell-profile modification
#   PULP_INSTALL_ARCHIVE — install this local release archive instead of
#     downloading one (used by the release smoke)
#   PULP_ALLOW_UNVERIFIED: set to 1 to install a release that is too old to
#     have a SHA256SUMS file
#   PULP_ACCEPT_CONTROL_BROKER_CUSTOM_INSTALL_ROOT — set to 1 to allow the
#     macOS health-only broker LaunchAgent when using a custom install root
#
# Scope:
#   Installs Pulp CLI tools and requests the matching SDK by default.
#   Shipyard and the GitHub CLI are separate contributor tools.

set -e

# ── Configuration ────────────────────────────────────────────────────────────

REPO="Generous-Corp/pulp"
INSTALL_DIR="${PULP_INSTALL_DIR:-$HOME/.pulp/bin}"
VERSION="${PULP_VERSION:-latest}"
NO_MODIFY_PATH="${PULP_NO_MODIFY_PATH:-0}"

while [ "$#" -gt 0 ]; do
    arg=$1
    shift
    case "$arg" in
        --version=|--version=-*) echo "Error: --version needs a value." >&2; exit 2 ;;
        --version=*) VERSION="${arg#*=}" ;;
        --version)
            case "${1:-}" in ""|-*) echo "Error: --version needs a value." >&2; exit 2 ;; esac
            VERSION=$1
            shift ;;
        --dir=)      echo "Error: --dir needs a value. Use --dir=. for the current directory." >&2
                     exit 2 ;;
        --dir=*)     INSTALL_DIR="${arg#*=}" ;;
        --dir)
            case "${1:-}" in ""|-*) echo "Error: --dir needs a value." >&2; exit 2 ;; esac
            INSTALL_DIR=$1
            shift ;;
        --no-modify-path) NO_MODIFY_PATH=1 ;;
        --help|-h)
            echo "Pulp CLI Installer"
            echo ""
            echo "Usage: curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh"
            echo ""
            echo "Options:"
            echo "  --version <ver> or --version=<ver>  Install specific version (default: latest)"
            echo "  --dir=<path>       Install directory (default: ~/.pulp/bin)"
            echo "  --dir <path>       Same option. Use --dir=. for the current directory."
            echo "                     Use a directory without colons or control characters."
            echo "                     If PATH selects another copy, use the printed command."
            echo "  --no-modify-path   Don't modify PATH or PULP_MCP_BINARY"
            echo ""
            echo "Environment variables:"
            echo "  PULP_INSTALL_DIR   Install directory"
            echo "  PULP_VERSION       Version to install"
            echo "  PULP_SKIP_SDK_INSTALL=1"
            echo "                       Install the CLI without downloading its SDK"
            echo "  PULP_NO_MODIFY_PATH"
            echo "                       Don't modify the shell profile"
            echo "  PULP_ALLOW_UNVERIFIED=1"
            echo "                       Install an old release that has no SHA256SUMS file"
            echo "  PULP_ACCEPT_CONTROL_BROKER_CUSTOM_INSTALL_ROOT"
            echo "                       Allow macOS broker activation from a custom root"
            echo ""
            echo "Scope:"
            echo "  Current releases require matching pulp, pulp-cpp and pulp-mcp."
            echo "  Close running tools first. If replacement fails, the installer"
            echo "  tries to restore your files and reports any saved originals."
            echo "  Installs CLI tools and requests the matching SDK by default."
            echo "  Does not install Shipyard or GitHub CLI (gh)."
            exit 0
            ;;
        *) echo "Error: unknown option. Run with --help for usage." >&2; exit 2 ;;
    esac
done

# Persisted paths must not depend on the directory from which the installer ran.
case "$INSTALL_DIR" in
    /*) ;;
    *) INSTALL_DIR="$(pwd)/$INSTALL_DIR" ;;
esac

# Do not turn a directory into extra profile lines or multiple PATH entries.
case "$INSTALL_DIR" in
    *[[:cntrl:]]*|*:*) echo "Error: choose a --dir without control characters or colons." >&2; exit 2 ;;
esac

# ── Platform detection ───────────────────────────────────────────────────────

OS="$(uname -s)"
ARCH="$(uname -m)"

case "$OS" in
    Darwin)
        case "$ARCH" in
            arm64|aarch64) PLATFORM="darwin-arm64" ;;
            x86_64)        PLATFORM="darwin-x64" ;;
            *)             echo "Error: unsupported architecture: $ARCH"; exit 1 ;;
        esac
        ;;
    Linux)
        case "$ARCH" in
            x86_64|amd64)  PLATFORM="linux-x64" ;;
            aarch64|arm64) PLATFORM="linux-arm64" ;;
            *)             echo "Error: unsupported architecture: $ARCH"; exit 1 ;;
        esac
        ;;
    *)
        echo "Error: unsupported OS: $OS"
        echo "For Windows, use: irm https://www.generouscorp.com/pulp/install.ps1 | iex"
        exit 1
        ;;
esac

# Testability / debugging hook: print the resolved platform and exit
# without touching the network. Exercised by
# test/test_install_platform_detect.sh with a mocked `uname`.
if [ "${PULP_PRINT_PLATFORM:-0}" = "1" ]; then
    echo "$PLATFORM"
    exit 0
fi

echo "Installing Pulp CLI for $PLATFORM..."

# ── Download ─────────────────────────────────────────────────────────────────

# verify_archive ARCHIVE NAME SHA256SUMS: stops unless ARCHIVE has the checksum
# that SHA256SUMS lists for NAME.
verify_archive() {
    EXPECTED_SHA=$(awk -v name="$2" '$2 == name || $2 == "*" name { print $1; exit }' "$3")
    if [ -z "$EXPECTED_SHA" ]; then
        echo "Error: SHA256SUMS does not list $2; nothing was installed." >&2
        exit 1
    fi
    if command -v sha256sum >/dev/null 2>&1; then
        ACTUAL_SHA=$(sha256sum < "$1")
    else
        ACTUAL_SHA=$(shasum -a 256 < "$1")
    fi
    ACTUAL_SHA=${ACTUAL_SHA%% *}
    if [ "$ACTUAL_SHA" != "$EXPECTED_SHA" ]; then
        echo "Error: the checksum of $2 is wrong; nothing was installed." >&2
        echo "  expected $EXPECTED_SHA" >&2
        echo "  got      ${ACTUAL_SHA:-none}" >&2
        exit 1
    fi
    echo "Checksum verified."
}

# PULP_INSTALL_ARCHIVE installs an archive that is already on disk, with no
# network: the release smoke uses it to install the artifact it is about to
# publish through this same script, before any download URL exists.
if [ -n "${PULP_INSTALL_ARCHIVE:-}" ]; then
    if [ ! -f "$PULP_INSTALL_ARCHIVE" ]; then
        echo "Error: PULP_INSTALL_ARCHIVE is not a file: $PULP_INSTALL_ARCHIVE"
        exit 1
    fi
    TMP_DIR=$(mktemp -d)
    trap 'rm -rf "$TMP_DIR"' EXIT
    echo "Using local archive $PULP_INSTALL_ARCHIVE"
    cp "$PULP_INSTALL_ARCHIVE" "$TMP_DIR/pulp.tar.gz"
else
    if [ "$VERSION" = "latest" ]; then
        RELEASE_URL="https://api.github.com/repos/$REPO/releases/latest"
        echo "Fetching latest release..."
        DOWNLOAD_URL=$(curl -fsSL "$RELEASE_URL" | grep "browser_download_url.*pulp-$PLATFORM" | head -1 | cut -d '"' -f 4)
    else
        DOWNLOAD_URL="https://github.com/$REPO/releases/download/v$VERSION/pulp-$PLATFORM.tar.gz"
    fi

    if [ -z "$DOWNLOAD_URL" ]; then
        echo "Error: could not find release for $PLATFORM"
        echo ""
        echo "Pre-built binaries may not be available yet."
        echo "To build from source instead:"
        echo "  git clone https://github.com/$REPO.git && cd pulp && ./setup.sh"
        exit 1
    fi

    # Create temp directory
    TMP_DIR=$(mktemp -d)
    trap 'rm -rf "$TMP_DIR"' EXIT

    echo "Downloading $DOWNLOAD_URL..."
    if ! curl -fsSL "$DOWNLOAD_URL" -o "$TMP_DIR/pulp.tar.gz"; then
        echo ""
        echo "Error: could not download pulp-$PLATFORM for this version."
        case "$PLATFORM" in
            darwin-x64)
                echo "The Intel (x86_64) macOS build ships in current releases, but"
                echo "older releases predate Intel support and won't have it. Try the"
                echo "latest release (omit --version), or build from source:"
                ;;
            *)
                echo "Pre-built binaries may not be available for this version."
                echo "To build from source instead:"
                ;;
        esac
        echo "  git clone https://github.com/$REPO.git && cd pulp && ./setup.sh"
        exit 1
    fi

    SUMS_STATUS=$(curl -sSL -w '%{http_code}' -o "$TMP_DIR/SHA256SUMS" "${DOWNLOAD_URL%/*}/SHA256SUMS") || SUMS_STATUS=failed
    if [ "$SUMS_STATUS" = "200" ]; then
        verify_archive "$TMP_DIR/pulp.tar.gz" "${DOWNLOAD_URL##*/}" "$TMP_DIR/SHA256SUMS"
    elif [ "$SUMS_STATUS" != "404" ]; then
        echo "Error: could not download SHA256SUMS ($SUMS_STATUS); nothing was installed." >&2
        exit 1
    elif [ "${PULP_ALLOW_UNVERIFIED:-0}" = "1" ]; then
        echo "Warning: this release has no SHA256SUMS file; installing it without a check." >&2
    else
        echo "Error: this release has no SHA256SUMS file, so its download cannot be checked." >&2
        echo "Install a newer release, or set PULP_ALLOW_UNVERIFIED=1 to install it anyway." >&2
        exit 1
    fi
fi

# ── Install ──────────────────────────────────────────────────────────────────

# Check a private extraction. An existing sibling on PATH or in the install
# directory must never fill a hole in the incoming release.
refuse_release() {
    echo "Error: $1. No tools were replaced. Retry with a complete Pulp CLI archive." >&2
    exit 1
}

# The native engine shipped separately from v0.78.0, the MCP server from
# v0.102.0. The launcher gained --version in v1.310.0. An untagged local
# archive must satisfy the current layout.
RELEASE_VERSION_PATTERN='^[0-9]+\.[0-9]+\.[0-9]+([-+][A-Za-z0-9.+-]+)?$'
release_layout() {
    printf '%s\n' "$1" | RELEASE_VERSION_PATTERN="$RELEASE_VERSION_PATTERN" awk -F. '
        NR > 1 { exit 1 }
        /^latest$/ { next }
        $0 !~ ENVIRON["RELEASE_VERSION_PATTERN"] { exit 1 }
        $1 == 0 && $2 < 78 { print "single"; next }
        $1 == 0 && $2 < 102 { print "dual"; next }
        $1 == 0 || ($1 == 1 && $2 < 310) { print "companions" }'
}

# Bound each version check, including a stalled executable. Give probes no
# access to the installer stream. Read the native version before project info.
probe_release() (
    cd "${3:-$VERIFY_DIR}" || exit 1
    unset PULP_USE_CPP PULP_RS_CPP_BINARY PULP_RS_CLI_VERSION PULP_UPGRADE_INSTALL_TARBALL_DIR
    export PULP_UPDATE_CHECK_DISABLED=1 PULP_NO_UPDATE_CHECK=1 PULP_HOME="$TMP_DIR/probe-home"
    ulimit -f 16
    "$1" "$2" </dev/null >"$TMP_DIR/version.out" 2>"$TMP_DIR/version.err" &
    pid=$!
    tries=0
    while kill -0 "$pid" 2>/dev/null; do
        if [ "$tries" -ge 300 ]; then
            kill -KILL "$pid" 2>/dev/null || :
            wait "$pid" 2>/dev/null || :
            echo "Version check timed out after 30 seconds" >"$TMP_DIR/version.err"
            exit 1
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    wait "$pid" || exit 1
    sed -n '1p' "$TMP_DIR/version.out"
)

# Loader failures often identify the missing shared library. Keep the
# native diagnostic on one line and strip terminal control characters.
probe_failed() {
    detail=$(LC_ALL=C tr '[:cntrl:]' ' ' < "$TMP_DIR/version.err" | head -c 768)
    refuse_release "Cannot run $1${detail:+ ($detail)}"
}

EXPECTED_VERSION=${VERSION#v}
if [ "$VERSION" = latest ] && [ -z "${PULP_INSTALL_ARCHIVE:-}" ]; then
    # A valid release URL names the tag even when the user asked for latest.
    EXPECTED_VERSION=$(printf '%s\n' "$DOWNLOAD_URL" | sed -n 's|.*/releases/download/v\([^/]*\)/[^/]*$|\1|p')
    [ -n "$EXPECTED_VERSION" ] || refuse_release "Cannot determine the requested release"
fi
LAYOUT=$(release_layout "$EXPECTED_VERSION") || refuse_release "Invalid Pulp release tag"
mkdir -p "$INSTALL_DIR"
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Keep the originals on the same volume. A missing staged file records
# a completed rename even when a signal arrives before the next command.
retire_stage() {
    # Never delete through the well-known name: a retry may have claimed it.
    retired=$(mktemp -d "$INSTALL_DIR/.pulp-retired.XXXXXXXX") || return 1
    mv "$stage" "$retired/saved" && rm -r "$retired" </dev/null
}

member_id() {
    if [ "$gnu_stat" = 1 ]; then stat -c '%d:%i:%s' "$1"; else stat -f '%d:%i:%z' "$1"; fi
}

unstarted_stage() (
    cd "$stage" || exit 1
    [ ! -e state ] && [ ! -L state ] || exit 1
    extras=$(find . ! -name . -prune ! -name pid ! -name old ! -name new ! -name undo ! -name verify \
        ! -name list ! -name ordered ! -name files ! -name dirs ! -name undo-dirs ! -name retiring -print) || exit 1
    [ -z "$extras" ] || exit 1
    invalid=$(find . \( -path ./verify -o -path ./old -o -path ./new -o -path ./undo \) ! -type d -print -o \
        -path ./verify -prune -o ! -type d ! -type f -print) || exit 1
    [ -z "$invalid" ] || exit 1
    if [ ! -e files ] && [ ! -e dirs ] && [ ! -e undo-dirs ] &&
       { [ -d verify ] || { [ ! -e list ] && [ ! -e ordered ]; }; }; then
        for dir in old new undo; do
            [ ! -d "$dir" ] || { entries=$(find "$dir" ! -path "$dir" -print) && [ -z "$entries" ]; } || exit 1
        done
        exit 0
    fi
    # Every rename consumes an incoming file. A new live directory also
    # means the swap may have begun, even with all incoming files present.
    entries=$(cd new && find . ! -name . -print) || exit 1
    inventory=$(printf '%s\n' "$entries" | LC_ALL=C sort) || exit 1
    [ -f ordered ] && [ -s ordered ] && [ "$inventory" = "$(cat ordered)" ] || exit 1
    for record in dirs undo-dirs; do
        [ -e "$record" ] || continue
        [ -f "$record" ] || exit 1
        while IFS= read -r member; do
            [ -n "$member" ] && [ ! -e "$INSTALL_DIR/$member" ] && [ ! -L "$INSTALL_DIR/$member" ] || exit 1
        done < "$record"
    done
)

finish_install() {
    trap '' HUP INT TERM
    trap - EXIT
    set +e
    restore_failed=0
    if [ "$swapping" = 1 ] && [ "$(cat "$stage/state")" != committed ]; then
        echo "Error: installation interrupted. Restoring the previous tools." >&2
        while IFS= read -r record; do
            member=${record#* }
            [ ! -e "$stage/new/$member" ] || continue
            live="$INSTALL_DIR/$member"
            held="$stage/undo/$member"
            # Claim the entry first. Another writer may have changed it
            # or may publish again before we can restore the original.
            if ! mv "$live" "$held"; then restore_failed=1; continue; fi
            expected=${record#?}
            if [ -L "$held" ] || [ "${expected%% *}" != "$(member_id "$held")" ]; then
                echo "Leaving changed file $live with its owner." >&2
                restore_failed=1
                saved=$held
            elif [ "${record#A}" != "$record" ]; then
                continue
            else
                saved="$stage/old/$member"
            fi
            # link(1) requires an exact destination, even if another process
            # has put a directory at the live name.
            link "$saved" "$live" || restore_failed=1
        done < "$stage/files"
        while IFS= read -r member; do
            [ ! -d "$INSTALL_DIR/$member" ] || rmdir "$INSTALL_DIR/$member" || restore_failed=1
        done < "$stage/undo-dirs"
        sync || restore_failed=1
    elif [ "$swapping" = 1 ]; then
        restore_failed=1
    fi
    if [ "$restore_failed" = 1 ]; then
        echo "Error: restore incomplete. Preserve current files and both $stage/old and $stage/undo." >&2
    else
        retire_stage
    fi
    rm -r "$TMP_DIR" </dev/null
    exit "$1"
}

stage="$INSTALL_DIR/.pulp-install"
swapping=0
if [ -e "$stage" ] || [ -L "$stage" ]; then
    owner=
    if [ ! -L "$stage" ] && [ -f "$stage/pid" ] && [ ! -L "$stage/pid" ]; then
        owner=$(sed -n 's/^pulp-v1 \([1-9][0-9]*\)$/\1/p' "$stage/pid")
    fi
    case "$owner" in
        ''|*[!0-9]*) echo "Cannot verify ownership of $stage. Preserve it and choose another --dir= path." >&2; exit 1 ;;
    esac
    if kill -0 "$owner" 2>/dev/null || ps -p "$owner" >/dev/null 2>&1; then
        echo "Pulp installer $owner is running. Wait before retrying." >&2
        exit 1
    fi
    if ! unstarted_stage &&
       ! { [ -f "$stage/state" ] && [ ! -L "$stage/state" ] && [ "$(cat "$stage/state")" = committed ] &&
           [ -f "$stage/files" ] && [ ! -L "$stage/files" ] &&
           awk '!/^[RA][0-9]+:[0-9]+:[0-9]+ .+/ {exit 1} END {if (!NR) exit 1}' "$stage/files"; }; then
        echo "Interrupted installation. Stop all Pulp updates. Read $stage/files." >&2
        echo "For moved entries (absent from new/) still matching the recorded device:inode:size, restore R files from $stage/old and delete A files from $INSTALL_DIR." >&2
        echo "Keep $stage if the plan or state is unclear. Preserve changed files and undo/. Remove only empty new directories listed in undo-dirs." >&2
        echo "After recovery, move .pulp-install aside before retrying." >&2
        exit 1
    fi
    # A killed installer may have published committed just before its sync.
    if [ -f "$stage/state" ] && ! sync; then
        echo "Cannot flush the previous installation. Keep $stage and retry after checking the volume." >&2
        exit 1
    fi
    # One cleaner wins. Recheck ownership in case another retry got here first.
    if ! mkdir "$stage/retiring" 2>/dev/null; then
        echo "Stale cleanup marker. Saved files remain in $stage. Stop all installers. Before retrying run" >&2
        printf "rmdir '%s'\n" "$(printf '%s' "$stage/retiring" | sed "s/'/'\\\\''/g")" >&2
        exit 1
    fi
    [ "$(cat "$stage/pid")" = "pulp-v1 $owner" ] || exit 1
    retire_stage
fi
mkdir -m 700 "$stage"
echo "pulp-v1 $$" > "$stage/pid"
gnu_stat=0
if stat -c '%i' "$stage" >/dev/null 2>&1; then gnu_stat=1; fi
trap 'finish_install $?' EXIT
VERIFY_DIR="$stage/verify"
mkdir "$VERIFY_DIR"
tar xzf "$TMP_DIR/pulp.tar.gz" -C "$VERIFY_DIR"
for tool in pulp pulp-cpp pulp-mcp; do
    entry="$VERIFY_DIR/$tool"
    # Optional in an old release does not mean unchecked when present.
    case "$LAYOUT:$tool" in
        single:pulp-cpp|single:pulp-mcp|dual:pulp-mcp)
            if [ ! -e "$entry" ] && [ ! -L "$entry" ]; then continue; fi ;;
    esac
    if [ -L "$entry" ] || [ ! -f "$entry" ] || [ ! -s "$entry" ] || [ ! -x "$entry" ]; then
        refuse_release "Missing or unusable $tool"
    fi
done
if [ -z "$LAYOUT" ]; then
    LAUNCHER=$(probe_release ./pulp --version) || probe_failed "pulp --version"
    printf '%s\n' "$LAUNCHER" | grep -Eq "$RELEASE_VERSION_PATTERN" ||
        refuse_release "Invalid pulp version"
    if [ "$EXPECTED_VERSION" != latest ] && [ "$LAUNCHER" != "$EXPECTED_VERSION" ]; then
        refuse_release "Expected pulp $EXPECTED_VERSION, received $LAUNCHER"
    fi
    EXPECTED_VERSION=$LAUNCHER
fi
if [ -f "$VERIFY_DIR/pulp-cpp" ]; then
    CPP=$(probe_release ./pulp-cpp version) || probe_failed "pulp-cpp version"
    [ "$CPP" = "Pulp SDK version: $EXPECTED_VERSION" ] ||
        refuse_release "pulp-cpp does not match pulp $EXPECTED_VERSION"
fi
HAS_MCP=0
if [ -f "$VERIFY_DIR/pulp-mcp" ]; then
    MCP=$(probe_release ./pulp-mcp --version) || probe_failed "pulp-mcp --version"
    [ "$MCP" = "pulp-mcp $EXPECTED_VERSION" ] ||
        refuse_release "pulp-mcp does not match pulp $EXPECTED_VERSION"
    HAS_MCP=1
fi

echo "Extracting to $INSTALL_DIR..."
CONTROL_BROKER_STAGE=""
CONTROL_PAYLOAD_HAS_COMPANIONS=0
if [ -f "$VERIFY_DIR/pulp-control-broker" ]; then
    mkdir "$TMP_DIR/control-broker-stage"
    CONTROL_BROKER_STAGE="$TMP_DIR/control-broker-stage/pulp-control-broker"
    mv "$VERIFY_DIR/pulp-control-broker" "$CONTROL_BROKER_STAGE"
    if [ -f "$VERIFY_DIR/pulp-control-standalone-host" ] &&
       [ -f "$VERIFY_DIR/pulp-control-standalone-host.inspector-capabilities.json" ] &&
       [ -f "$VERIFY_DIR/libwgpu_native.dylib" ]; then
        CONTROL_PAYLOAD_HAS_COMPANIONS=1
        CONTROL_STANDALONE_HOST_STAGE="$TMP_DIR/control-broker-stage/pulp-control-standalone-host"
        CONTROL_STANDALONE_MANIFEST_STAGE="$CONTROL_STANDALONE_HOST_STAGE.inspector-capabilities.json"
        CONTROL_STANDALONE_RUNTIME_STAGE="$TMP_DIR/control-broker-stage/libwgpu_native.dylib"
        mv "$VERIFY_DIR/pulp-control-standalone-host" "$CONTROL_STANDALONE_HOST_STAGE"
        mv "$VERIFY_DIR/pulp-control-standalone-host.inspector-capabilities.json" "$CONTROL_STANDALONE_MANIFEST_STAGE"
        # The CLI also needs the runtime when optional activation fails.
        cp -p "$VERIFY_DIR/libwgpu_native.dylib" "$CONTROL_STANDALONE_RUNTIME_STAGE"
    fi
fi

# Reject links, special files and ambiguous line-delimited paths before
# following any member into a live directory.
invalid=$(cd "$VERIFY_DIR" && find . \( -name '*
*' -o \( ! -type d ! -type f \) \) -print)
[ -z "$invalid" ] || refuse_release "Unsupported archive path $invalid"
mkdir "$stage/old" "$stage/undo"
(cd "$VERIFY_DIR" && find . ! -name . -print) > "$stage/list"
LC_ALL=C sort "$stage/list" > "$stage/ordered"
mv "$VERIFY_DIR" "$stage/new"
: > "$stage/files"
: > "$stage/dirs"
while IFS= read -r entry; do
    member=${entry#./}
    live="$INSTALL_DIR/$member"
    if [ -L "$live" ] || [ "$live" -ef "$stage" ]; then
        echo "Unsafe destination $live. Move the link aside or choose another --dir= path." >&2
        exit 1
    fi
    if [ -d "$stage/new/$member" ]; then
        if [ ! -d "$live" ]; then
            [ ! -e "$live" ] || refuse_release "Expected a directory at $live"
            printf '%s\n' "$member" >> "$stage/dirs"
        fi
        mkdir "$stage/old/$member" "$stage/undo/$member"
    else
        # Record replacements separately from additions. An inaccessible
        # backup must never be mistaken for a previously absent tool.
        action=A
        if [ -e "$live" ]; then
            [ -f "$live" ] || refuse_release "Expected a regular file at $live"
            ln "$live" "$stage/old/$member" || refuse_release "Cannot save $live"
            action=R
        fi
        identity=$(member_id "$stage/new/$member")
        printf '%s%s %s\n' "$action" "$identity" "$member" >> "$stage/files"
    fi
done < "$stage/ordered"

LC_ALL=C sort -r "$stage/dirs" > "$stage/undo-dirs"
echo swapping > "$stage/state"
sync
swapping=1
while IFS= read -r member; do
    mkdir "$INSTALL_DIR/$member"
done < "$stage/dirs"
while IFS= read -r record; do
    member=${record#* }
    mv -f "$stage/new/$member" "$INSTALL_DIR/$member"
done < "$stage/files"
echo committed > "$stage/done"
mv -f "$stage/done" "$stage/state"
sync
swapping=0

quote_sh_profile_value() {
    QUOTED_VALUE=$(printf '%s' "$1" | sed "s/'/'\\\\''/g")
    printf "'%s'" "$QUOTED_VALUE"
}

quote_fish_profile_value() {
    QUOTED_VALUE=$(printf '%s' "$1" |
        sed -e 's/\\/\\\\/g' -e "s/'/\\\\'/g")
    printf "'%s'" "$QUOTED_VALUE"
}

quote_for_shell() {
    case "$SHELL_NAME" in
        fish) quote_fish_profile_value "$1" ;;
        *) quote_sh_profile_value "$1" ;;
    esac
}

SHELL_NAME=$(basename "${SHELL:-/bin/sh}")
PULP_COMMAND=$(quote_for_shell "$INSTALL_DIR/pulp")

# The broker is deliberately health-only here. The hidden Rust reconciler
# owns codesign/plist/launchctl validation and rollback; this shell installer
# never duplicates those security-sensitive operations.
if [ -n "$CONTROL_BROKER_STAGE" ]; then
    CONTROL_BROKER_RECONCILE_FAILED=0
    if [ "$CONTROL_PAYLOAD_HAS_COMPANIONS" = "0" ]; then
        if [ "${PULP_ACCEPT_CONTROL_BROKER_CUSTOM_INSTALL_ROOT:-0}" = "1" ]; then
            "$INSTALL_DIR/pulp" __control-broker-reconcile \
                --broker "$CONTROL_BROKER_STAGE" --accept-custom-root || \
                CONTROL_BROKER_RECONCILE_FAILED=1
        else
            "$INSTALL_DIR/pulp" __control-broker-reconcile \
                --broker "$CONTROL_BROKER_STAGE" || \
                CONTROL_BROKER_RECONCILE_FAILED=1
        fi
    elif [ "${PULP_ACCEPT_CONTROL_BROKER_CUSTOM_INSTALL_ROOT:-0}" = "1" ]; then
        "$INSTALL_DIR/pulp" __control-broker-reconcile \
            --broker "$CONTROL_BROKER_STAGE" \
            --standalone-host "$CONTROL_STANDALONE_HOST_STAGE" \
            --standalone-manifest "$CONTROL_STANDALONE_MANIFEST_STAGE" \
            --standalone-runtime "$CONTROL_STANDALONE_RUNTIME_STAGE" \
            --accept-custom-root || \
            CONTROL_BROKER_RECONCILE_FAILED=1
    else
        "$INSTALL_DIR/pulp" __control-broker-reconcile \
            --broker "$CONTROL_BROKER_STAGE" \
            --standalone-host "$CONTROL_STANDALONE_HOST_STAGE" \
            --standalone-manifest "$CONTROL_STANDALONE_MANIFEST_STAGE" \
            --standalone-runtime "$CONTROL_STANDALONE_RUNTIME_STAGE" || \
            CONTROL_BROKER_RECONCILE_FAILED=1
    fi
    # The broker is optional: the CLI, its sibling binaries and their shared
    # runtime are already installed, so a broker that cannot activate is a
    # warning, never a failed install.
    if [ "$CONTROL_BROKER_RECONCILE_FAILED" = "1" ]; then
        echo "Warning: Pulp CLI installed, but control broker activation failed."
        echo "The optional health-only broker is not running; the CLI works without it."
        printf "After correcting the error, run %s doctor --only 'Control broker'\n" "$PULP_COMMAND"
    fi
fi

# Verify only after service reconciliation. Running the newly installed CLI
# earlier would enter the bounded legacy-upgrade recovery path while the fresh
# installer's broker is still deliberately staged outside the install root.
INSTALLED_VERSION=$(probe_release "$INSTALL_DIR/pulp" --version "$INSTALL_DIR") || INSTALLED_VERSION=unknown
echo "Installed: pulp $INSTALLED_VERSION"

# ── SDK ──────────────────────────────────────────────────────────────────────
#
# pulp #2087 — install.sh used to install only the CLI. Users would then
# `pulp build` against a non-existent (or ancient) SDK, get cryptic errors,
# and never realize the CLI/SDK distinction. Install the matching SDK now
# so the next `pulp build` Just Works.
#
# Skippable for power users who want to manage SDKs manually
# (PULP_SKIP_SDK_INSTALL=1).

# sdk status names the cache directory. A partial extraction can have
# that name and even a version file without a usable package entry point.
sdk_files_match() {
    [ -f "$SDK_CACHE/version.txt" ] &&
    [ "$(cat "$SDK_CACHE/version.txt")" = "$SDK_TARGET" ] &&
    [ -f "$SDK_CMAKE/PulpConfig.cmake" ] &&
    [ -f "$SDK_CMAKE/PulpConfigVersion.cmake" ] &&
    [ -f "$SDK_CMAKE/PulpTargets.cmake" ] &&
    grep -Eq '^[[:space:]]*include\(.*PulpTargets\.cmake' "$SDK_CMAKE/PulpConfig.cmake" &&
    grep -Fqx "set(PACKAGE_VERSION \"$SDK_TARGET\")" "$SDK_CMAKE/PulpConfigVersion.cmake" &&
    grep -Eq '^[[:space:]]*add_library\(Pulp::' "$SDK_CMAKE/PulpTargets.cmake"
}

sdk_cache_absent() {
    [ ! -L "$SDK_CACHE" ] || return 1
    [ -e "$SDK_CACHE" ] || return 0
    [ -d "$SDK_CACHE" ] && [ -r "$SDK_CACHE" ] && [ -x "$SDK_CACHE" ] || return 1
    for entry in "$SDK_CACHE"/* "$SDK_CACHE"/.[!.]* "$SDK_CACHE"/..?*; do
        if [ -e "$entry" ] || [ -L "$entry" ]; then return 1; fi
    done
}

SDK_VERIFIED=0
if [ "${PULP_SKIP_SDK_INSTALL:-0}" != "1" ]; then
    echo ""
    SDK_LOG="$TMP_DIR/sdk-install.log"
    SDK_TARGET="$EXPECTED_VERSION"
    SDK_CACHE="${PULP_HOME:-$HOME/.pulp}/sdk/$SDK_TARGET"
    SDK_CMAKE="$SDK_CACHE/lib/cmake/Pulp"
    # A retry in an incomplete directory can return the same bad marker or
    # overwrite the user's files. Preserve that directory for inspection.
    if { sdk_cache_absent || sdk_files_match; } && (
        unset PULP_USE_CPP PULP_RS_CPP_BINARY PULP_RS_CLI_VERSION PULP_UPGRADE_INSTALL_TARBALL_DIR
        "$INSTALL_DIR/pulp" sdk install --version "$SDK_TARGET" </dev/null >"$SDK_LOG" 2>&1 &&
        "$INSTALL_DIR/pulp" sdk status </dev/null >"$TMP_DIR/sdk-status" 2>>"$SDK_LOG" &&
        awk -v ver="v$SDK_TARGET" '$1 == ver && $2 == "(downloaded)" {found=1}
            END {exit !found}' "$TMP_DIR/sdk-status" &&
        sdk_files_match
    ); then
        SDK_VERIFIED=1
        echo "Verified SDK v$SDK_TARGET package metadata at $SDK_CACHE."
        printf 'Check the project SDK pin with %s doctor --versions.\n' "$PULP_COMMAND"
    else
        echo "Warning: CLI installed, but the downloaded SDK v$SDK_TARGET could not be confirmed."
        if ! sdk_cache_absent && ! sdk_files_match; then
            echo "Incomplete or mismatched SDK cache at $SDK_CACHE."
            echo "Move only this version directory aside before retrying. Keep other versions and project pins."
        fi
        printf 'Retry with: %s sdk install --version %s\n' "$PULP_COMMAND" "$SDK_TARGET"
        tail -5 "$SDK_LOG" 2>/dev/null | sed 's/^/    /'
    fi
fi

# ── Shell environment ────────────────────────────────────────────────────────

PATH_VALUE=$(quote_for_shell "$INSTALL_DIR")
MCP_VALUE=$(quote_for_shell "$INSTALL_DIR/pulp-mcp")
PATH_LINE="export PATH=$PATH_VALUE:\$PATH"
MCP_LINE="export PULP_MCP_BINARY=$MCP_VALUE"
if [ "$SHELL_NAME" = fish ]; then
    PATH_LINE="set -gx PATH $PATH_VALUE \$PATH"
    MCP_LINE="set -gx PULP_MCP_BINARY $MCP_VALUE"
fi

# This is the installer's current search path. Never run a different program
# for its version, even if it has files named pulp-cpp and pulp-mcp beside it.
winner=$(command -v pulp 2>/dev/null || :)
if [ -n "$winner" ] && ! [ "$winner" -ef "$INSTALL_DIR/pulp" ]; then
    printf 'Warning: PATH selects %s (version unknown).\n' "$winner" >&2
    printf 'Installed %s (%s).\n' "$INSTALL_DIR/pulp" "$EXPECTED_VERSION" >&2
    if [ -z "$LAYOUT" ]; then flag=--version; else flag=--help; fi
    printf 'Run: /usr/bin/env -u PULP_USE_CPP -u PULP_RS_CLI_VERSION -u PULP_RS_CPP_BINARY %s %s\n' \
        "$PULP_COMMAND" "$flag" >&2
fi

has_server=0
if [ "$HAS_MCP" = 1 ] && [ -x "$INSTALL_DIR/pulp-mcp" ]; then
    has_server=1
fi
# Compare only complete installer-managed blocks, without executing profile text.
# The inherited value can belong to an earlier install whose files are gone.
managed_server_matches() {
    managed_quoted=$(quote_for_shell "$PULP_MCP_BINARY")
    PULP_MANAGED_VALUE="$PULP_MCP_BINARY" PULP_MANAGED_QUOTED="$managed_quoted" awk '
        BEGIN { sq = sprintf("%c", 39); dq = sprintf("%c", 34) }
        $0 == "# >>> Pulp MCP (managed by installer) >>>" { starts++; inside=1; next }
        $0 == "# <<< Pulp MCP (managed by installer) <<<" { ends++; inside=0; closed=1; next }
        inside {
            lines++
            value = ENVIRON["PULP_MANAGED_VALUE"]
            quoted = ENVIRON["PULP_MANAGED_QUOTED"]
            posix = "export PULP_MCP_BINARY=" quoted
            fishline = "set -gx PULP_MCP_BINARY " quoted
            bashline = "if [ -z \"${PULP_MCP_BINARY+x}\" ]; then " posix "; fi"
            if ($0 == posix || $0 == fishline || $0 == bashline) matched=1
            # Older installer blocks used double quotes for simple literal paths.
            if (value !~ /[\\"$`]/ && $0 == "export PULP_MCP_BINARY=" dq value dq) matched=1
        }
        END { exit !(starts == 1 && ends == 1 && closed && !inside && lines == 1 && matched) }
    ' "$1" 2>/dev/null
}

managed_server_selected() {
    case "$SHELL_NAME" in
        bash)
            managed_server_matches "$HOME/.bashrc" ||
            managed_server_matches "$HOME/.bash_profile" ||
            managed_server_matches "$HOME/.profile" ;;
        zsh) managed_server_matches "$HOME/.zshrc" ;;
        fish) managed_server_matches "$HOME/.config/fish/config.fish" ;;
        *) managed_server_matches "$HOME/.profile" ;;
    esac
}

keep_server=0
if [ "$has_server" = 1 ] && [ -n "${PULP_MCP_BINARY:-}" ] &&
   ! [ "$PULP_MCP_BINARY" -ef "$INSTALL_DIR/pulp-mcp" ] &&
   ! managed_server_selected; then
    keep_server=1
    printf 'PULP_MCP_BINARY selects %s. Installed server: %s. Check the client before restarting MCP.\n' \
        "$PULP_MCP_BINARY" "$INSTALL_DIR/pulp-mcp" >&2
fi

if [ "$NO_MODIFY_PATH" = "1" ]; then
    echo ""
    echo "Skipping shell-profile modification. Add manually:"
    printf '  %s\n' "$PATH_LINE"
    if [ "$has_server" = 1 ] && [ "$keep_server" = 0 ]; then
        printf '  %s\n' "$MCP_LINE"
    fi
else
    case "$SHELL_NAME" in
        zsh)  PROFILE="$HOME/.zshrc" ;;
        bash)
            if [ -f "$HOME/.bash_profile" ]; then PROFILE="$HOME/.bash_profile"
            else PROFILE="$HOME/.bashrc"; fi
            ;;
        fish)
            PROFILE="$HOME/.config/fish/config.fish"
            mkdir -p "$HOME/.config/fish"
            ;;
        *)    PROFILE="$HOME/.profile" ;;
    esac

    if [ "$SHELL_NAME" = "bash" ]; then
        # Both Bash profiles can run. An earlier assignment takes precedence.
        MCP_LINE="if [ -z \"\${PULP_MCP_BINARY+x}\" ]; then $MCP_LINE; fi"
    fi

    # Parse literal PATH entries without sourcing a profile. A space inside
    # quotes belongs to the path. A quote ending before a suffix is not a boundary.
    profile_has_install_path() {
        PULP_PROFILE_INSTALL_DIR="$INSTALL_DIR" PULP_PROFILE_SHELL="$SHELL_NAME" awk '
            BEGIN {
                want = ENVIRON["PULP_PROFILE_INSTALL_DIR"]
                fish = ENVIRON["PULP_PROFILE_SHELL"] == "fish"
                sq = sprintf("%c", 39)
            }
            function normalized_path(path) {
                if (path ~ /^\/+$/) return "/"
                sub(/\/+$/, "", path)
                return path
            }
            function equal_path(part) {
                return normalized_path(part) == normalized_path(want)
            }
            function matches(line,    i,c,q,n,part,depth,stack,inner) {
                for (i = 1; i <= length(line); ++i) {
                    c = substr(line, i, 1)
                    if (c == "\\" && (q != sq || fish)) {
                        n = substr(line, i + 1, 1)
                        if (q == "" || n == "\\" || n == q ||
                            (q == "\"" && (n == "$" || n == sprintf("%c", 96)))) {
                            part = part n
                            ++i
                            continue
                        }
                    }
                    # Treat balanced expansions as opaque, never as literal paths.
                    if (q != sq && c == "$" && substr(line, i + 1, 1) ~ /[({]/) {
                        n = substr(line, ++i, 1)
                        stack = (n == "(" ? ")" : "}")
                        depth = 1
                        inner = ""
                        while (depth && ++i <= length(line)) {
                            c = substr(line, i, 1)
                            if (c == "\\") { ++i; continue }
                            if (inner != "") { if (c == inner) inner = ""; continue }
                            if (c == sq || c == "\"") { inner = c; continue }
                            if (c == "$" && substr(line, i + 1, 1) ~ /[({]/) {
                                n = substr(line, ++i, 1)
                                stack = stack (n == "(" ? ")" : "}")
                                depth++
                            } else if (c == substr(stack, depth, 1)) {
                                stack = substr(stack, 1, --depth)
                            } else if (c == "(" && substr(stack, depth, 1) == ")") {
                                stack = stack ")"; depth++
                            }
                        }
                        if (depth) return 0
                        part = part "\001"
                        continue
                    }
                    if (q != sq && c == sprintf("%c", 96)) {
                        while (++i <= length(line)) {
                            c = substr(line, i, 1)
                            if (c == "\\") { ++i; continue }
                            if (c == sprintf("%c", 96)) break
                        }
                        if (i > length(line)) return 0
                        part = part "\001"
                        continue
                    }
                    if (q != "" && c == q) { q = ""; continue }
                    if (q == "" && (c == sq || c == "\"")) { q = c; continue }
                    if (q == "" && (c == ";" || (fish && c == "#" && part == ""))) break
                    if (q == "" && c ~ /[[:space:]]/ && !fish) break
                    if (c == ":" || (fish && q == "" && c ~ /[[:space:]]/)) {
                        if (equal_path(part)) return 1
                        part = ""
                        continue
                    }
                    part = part c
                }
                return q == "" && equal_path(part)
            }
            {
                if (fish) {
                    if (!sub(/^[[:space:]]*set[[:space:]]+(-[^[:space:]]+[[:space:]]+)*PATH[[:space:]]+/, "")) next
                } else if (!sub(/^[[:space:]]*(export[[:space:]]+)?PATH=/, "")) next
                if (matches($0)) { found = 1; exit }
            }
            END { exit(found ? 0 : 1) }
        ' "$PROFILE" 2>/dev/null
    }

    if ! profile_has_install_path; then
        echo "" >> "$PROFILE"
        echo "# Pulp CLI" >> "$PROFILE"
        printf '%s\n' "$PATH_LINE" >> "$PROFILE"
        printf 'Added %s to PATH in %s\n' "$INSTALL_DIR" "$PROFILE"
    fi
    ensure_mcp_profile() {
        MCP_PROFILE="$1"
        MCP_START="# >>> Pulp MCP (managed by installer) >>>"
        MCP_END="# <<< Pulp MCP (managed by installer) <<<"
        if [ -f "$MCP_PROFILE" ]; then
            MCP_MARKER_SHAPE=$(awk -v start="$MCP_START" -v end="$MCP_END" '
                $0 == start { starts += 1; start_line = NR }
                $0 == end { ends += 1; end_line = NR }
                END {
                    if (starts == 0 && ends == 0) print "none"
                    else if (starts == 1 && ends == 1 && start_line < end_line) print "valid"
                    else print "malformed"
                }
            ' "$MCP_PROFILE")
        else
            MCP_MARKER_SHAPE="none"
        fi
        if [ "$MCP_MARKER_SHAPE" = "valid" ]; then
                # Preserve symlinked profiles used by dotfile managers: update
                # the target atomically instead of replacing the link itself.
                MCP_TARGET="$MCP_PROFILE"
                if [ -L "$MCP_PROFILE" ]; then
                    MCP_LINK_TARGET=$(readlink "$MCP_PROFILE")
                    case "$MCP_LINK_TARGET" in
                        /*) MCP_TARGET="$MCP_LINK_TARGET" ;;
                        *) MCP_TARGET="$(dirname "$MCP_PROFILE")/$MCP_LINK_TARGET" ;;
                    esac
                fi
                MCP_TMP="${MCP_TARGET}.pulp-mcp.tmp.$$"
                MCP_RENDER="${MCP_TMP}.render"
                cp -p "$MCP_TARGET" "$MCP_TMP"
                PULP_MCP_RENDER_LINE="$MCP_LINE" \
                awk -v start="$MCP_START" -v end="$MCP_END" '
                    $0 == start {
                        print start
                        print ENVIRON["PULP_MCP_RENDER_LINE"]
                        managed = 1
                        next
                    }
                    managed && $0 == end { print end; managed = 0; next }
                    !managed { print }
                ' "$MCP_TARGET" > "$MCP_RENDER"
                cat "$MCP_RENDER" > "$MCP_TMP"
                rm "$MCP_RENDER"
                mv "$MCP_TMP" "$MCP_TARGET"
                echo "Updated PULP_MCP_BINARY in $MCP_PROFILE"
        elif [ "$MCP_MARKER_SHAPE" = "malformed" ]; then
            echo "Preserved malformed Pulp MCP block in $MCP_PROFILE; repair it manually"
        elif awk '
            /^[[:space:]]*#/ { next }
            {
                statement = $0
                sub(/^[[:space:]]+/, "", statement)
                if (statement ~ /^export[[:space:]]+/) {
                    sub(/^export[[:space:]]+/, "", statement)
                }
                if (statement ~ /^PULP_MCP_BINARY[[:space:]]*=/) {
                    found = 1
                }
                token_count = split(statement, tokens, /[[:space:]]+/)
                if (tokens[1] == "set") {
                    inactive = 0
                    for (i = 2; i <= token_count; ++i) {
                        if (tokens[i] == "-e" || tokens[i] == "--erase" ||
                            tokens[i] == "-q" || tokens[i] == "--query") {
                            inactive = 1
                        } else if (substr(tokens[i], 1, 1) != "-") {
                            if (tokens[i] == "PULP_MCP_BINARY" && !inactive) {
                                found = 1
                            }
                            break
                        }
                    }
                }
            }
            END { exit(found ? 0 : 1) }
        ' "$MCP_PROFILE" 2>/dev/null; then
            echo "Preserved user-managed PULP_MCP_BINARY in $MCP_PROFILE"
        else
            echo "" >> "$MCP_PROFILE"
            printf '%s\n' "$MCP_START" >> "$MCP_PROFILE"
            printf '%s\n' "$MCP_LINE" >> "$MCP_PROFILE"
            printf '%s\n' "$MCP_END" >> "$MCP_PROFILE"
            echo "Added PULP_MCP_BINARY to $MCP_PROFILE"
        fi
    }

    if [ "$has_server" = 1 ] && [ "$keep_server" = 0 ]; then
        if [ "$SHELL_NAME" = "bash" ]; then
            ensure_mcp_profile "$HOME/.bashrc"
            if [ -f "$HOME/.bash_profile" ]; then
                ensure_mcp_profile "$HOME/.bash_profile"
            else
                ensure_mcp_profile "$HOME/.profile"
            fi
        else
            ensure_mcp_profile "$PROFILE"
        fi
    fi
fi

# ── Done ─────────────────────────────────────────────────────────────────────

echo ""
echo "Pulp installed successfully!"
if [ "$SDK_VERIFIED" = 1 ]; then
    echo "Pulp CLI + matching SDK metadata confirmed. Build your project to verify its dependencies."
else
    printf 'Pulp CLI installed. Check SDK versions with %s sdk status.\n' "$PULP_COMMAND"
fi
echo "(Shipyard and GitHub CLI are NOT installed by this script.)"
echo ""
echo "Get started:"
printf '  %s create MyPlugin     # create your first plugin\n' "$PULP_COMMAND"
printf '  %s doctor              # check your environment\n' "$PULP_COMMAND"
printf '  %s sdk status          # see installed SDK versions\n' "$PULP_COMMAND"
echo ""
echo "Stay current (or pin a project):"
printf '  %s upgrade --check-only  # check for a newer release\n' "$PULP_COMMAND"
if [ -z "$LAYOUT" ] && [ -z "${PULP_USE_CPP:-}" ]; then
    printf '  %s upgrade --install     # install CLI tools with the Rust launcher\n' "$PULP_COMMAND"
fi
printf '  %s sdk install         # add the latest SDK\n' "$PULP_COMMAND"
printf '  %s project pin X.Y.Z   # replace X.Y.Z with the project SDK version\n' "$PULP_COMMAND"
echo ""
echo "Or clone the framework:"
echo "  git clone https://github.com/$REPO.git"
echo "  cd pulp && ./setup.sh"
echo "  ./tools/install-shipyard.sh   # optional: source-checkout PR/CI tooling"
echo ""
if [ "$NO_MODIFY_PATH" != "1" ]; then
    case "$SHELL_NAME" in
        fish) echo "Restart your shell and run type -a pulp to check the launcher." ;;
        *) echo "Restart your shell and run command -v pulp to check the launcher." ;;
    esac
fi
