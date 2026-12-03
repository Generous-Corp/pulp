#!/usr/bin/env bash
# Install (or remove) the daily lane reaper LaunchAgent.
#
#   install-lane-reaper-launchagent.sh --root <lanes dir>            install
#   install-lane-reaper-launchagent.sh --print --root <lanes dir>    render only
#   install-lane-reaper-launchagent.sh --uninstall                   remove
#
# The installed job is always a dry run: it logs what it would reclaim, with
# the plan id, to ~/Library/Logs/pulp-lane-reaper.log and deletes nothing.
# Acting needs a person to review that plan and run
# `clean_lane_builds.py --yes --plan-id <id>`, so there is no unattended
# acting mode. The job runs the reaper from the checkout that holds this
# script, so install from a checkout that tracks main.
#
# The plist is built with python3's plistlib, so a path holding `&`, `<`, a
# quote or a space is serialized as a value and round-trips. The new file is
# staged beside the installed one and linted before it replaces anything.
set -euo pipefail

LABEL="com.danielraffel.pulp.lane-reaper"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CHECKOUT="$(cd "$HERE/../.." && pwd)"
DEST_DIR="${PULP_LANE_REAPER_PLIST_DIR:-$HOME/Library/LaunchAgents}"
DEST="$DEST_DIR/$LABEL.plist"

root="" print_only=0 uninstall=0
while [ $# -gt 0 ]; do
  case "$1" in
    --root) root="${2:?--root needs a directory}"; shift 2 ;;
    --act)
      echo "--act is not supported: acting needs a reviewed plan id, so run" >&2
      echo "  tools/scripts/clean_lane_builds.py --root <lanes dir> --yes --plan-id <id>" >&2
      echo "by hand after reading the dry run." >&2
      exit 2 ;;
    --print) print_only=1; shift ;;
    --uninstall) uninstall=1; shift ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [ "$uninstall" = 1 ]; then
  launchctl bootout "gui/$(id -u)/$LABEL" 2>/dev/null || true
  rm -f "$DEST"
  echo "removed $LABEL"
  exit 0
fi

[ -n "$root" ] || { echo "--root is required" >&2; exit 2; }
[ -d "$root" ] || { echo "root $root is not a directory" >&2; exit 2; }
root="$(cd "$root" && pwd)"

# Writes the plist for the given paths to stdout.
render() {
  python3 - "$LABEL" "$CHECKOUT" "$root" "$HOME" <<'PY'
import plistlib
import sys

label, checkout, root, home = sys.argv[1:5]
plist = {
    "Label": label,
    "ProgramArguments": ["/usr/bin/env", "python3",
                         f"{checkout}/tools/scripts/clean_lane_builds.py", "--root", root],
    "StartCalendarInterval": {"Hour": 4, "Minute": 30},
    "ProcessType": "Background",
    "Nice": 19,
    "LowPriorityIO": True,
    "StandardOutPath": f"{home}/Library/Logs/pulp-lane-reaper.log",
    "StandardErrorPath": f"{home}/Library/Logs/pulp-lane-reaper.log",
    "EnvironmentVariables": {
        "PATH": f"/opt/homebrew/bin:/usr/local/bin:{home}/.local/bin:/usr/bin:/bin:/usr/sbin:/sbin",
    },
}
sys.stdout.buffer.write(plistlib.dumps(plist))
PY
}

if [ "$print_only" = 1 ]; then
  render
  exit 0
fi

mkdir -p "$DEST_DIR" "$HOME/Library/Logs"
staged="$(mktemp "$DEST_DIR/.$LABEL.XXXXXX")"
trap 'rm -f "$staged"' EXIT
render > "$staged"
# Lint the staged file; the installed one is untouched when this fails.
plutil -lint "$staged" >/dev/null
mv -f "$staged" "$DEST"
trap - EXIT
launchctl bootout "gui/$(id -u)/$LABEL" 2>/dev/null || true
launchctl bootstrap "gui/$(id -u)" "$DEST"
echo "installed $LABEL for $root, daily 04:30, dry run (logs only)"
