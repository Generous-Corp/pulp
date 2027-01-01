#!/usr/bin/env bash
# Run a build command under a tartci host build-lease when one is available.
#
# Shipyard's `local` mac backend runs the .shipyard/config.toml build string
# directly on the host — it does NOT go through the pulp CLI, so the CLI's
# lease integration never sees it. That is the path that oversubscribed a
# shared Mac (a validation build racing agent builds with no shared budget).
#
# This wrapper closes that gap: when tartci is installed it acquires a build
# lease sized from the host profile, exports the granted parallelism, runs the
# build, and releases on exit. SIGKILL cannot run shell cleanup; tartci bounds
# that recovery by revalidating PID + process-start + boot identity under the
# store lock at the next acquire, before capacity is calculated. When tartci is
# absent (e.g. inside a build VM, or a plain checkout) this falls back to the
# tier-0 bound. Usage:
#
#   tools/ci/governed-build.sh cmake --build build [--target ...]
#   tools/ci/governed-build.sh --dry-run cmake --build build [--target ...]
#   tools/ci/governed-build.sh --probe-jobs   # print the share a build would get
#
# Build class (PULP_BUILD_CLASS, default `interactive`):
#   interactive  someone is waiting (`pulp build`, a manual build, a release or
#                packaging build). Normal QoS always — never `taskpolicy -b`.
#                On a class-aware tartci it asks for a share it may take
#                partially, waits briefly for one rather than dropping to the
#                background floor, and may borrow idle gate-reserved cores
#                where the host lends them.
#   background   Shipyard-local PR validations and other opportunistic work
#                (.shipyard/config.toml sets it on every stage). Capped at the
#                host's background share; keeps the role QoS and agent floor.
#
# Before any lease is requested it refuses two things that waste a shared host:
# a source checkout in a temporary directory (checkout_location_guard.py; the
# same rule the root CMake configure applies), and a second `cmake --build`
# into a build directory another live build already holds
# (build_dir_lock.py --no-wait, which names the holder).
#
# The build command should not carry its own --parallel/-j (a bare flag is
# rejected by build_parallelism_guard.py anyway); CMAKE_BUILD_PARALLEL_LEVEL
# from this wrapper governs it. If one is present, its count is a request:
# the lower of it and PULP_BUILD_JOBS caps the lease, and the flag is
# rewritten to the final share, so it can never exceed the lease. A
# CMAKE_BUILD_PARALLEL_LEVEL the caller exported is a request in the same way;
# the wrapper then exports the final share under that name.
set -euo pipefail

if [ "$#" -eq 0 ]; then
  echo "governed-build: usage: governed-build.sh <build command...>" >&2
  exit 2
fi

# A dry run reports the bounded share and exact command without acquiring a
# lease, taking a build-dir lock, writing a marker, or recording metrics.
DRY_RUN=0
if [ "${1:-}" = "--dry-run" ]; then
  DRY_RUN=1
  shift
  if [ "$#" -eq 0 ]; then
    echo "governed-build: --dry-run requires a build command" >&2
    exit 2
  fi
fi

log() { echo "[governed-build] $*" >&2; }

GOVERNED_SCRIPT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")"
GOVERNED_REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

# Read-only verification shared with local gates. The wrapper owns the lease.
held_lease_jobs() {
  python3 - "${PULP_TARTCI_BIN:-$(command -v tartci)}" <<'PYTHON'
import json, os, subprocess, sys, time
try:
    def call(*args):
        return subprocess.check_output(args, text=True, timeout=10).strip()
    def status():
        # TartCI can return complete JSON with a nonzero status when another
        # lease has a stale heartbeat. Keep the JSON and classify its problems
        # below. Retry only when the response is not usable JSON.
        for again in (True, True, False):
            got = subprocess.run([sys.argv[1], "leases", "status", "--json"],
                                 capture_output=True, text=True, timeout=10)
            try:
                json.loads(got.stdout)
            except json.JSONDecodeError:
                pass
            else:
                return got.stdout
            said = (got.stderr.strip().splitlines() or ["no message"])[-1]
            if again:
                time.sleep(float(os.environ.get("PULP_LEASE_STATUS_RETRY_S", "2")))
        raise ValueError(f"tartci leases status exited {got.returncode} three times: {said}")
    data = json.loads(status())
    if type(data) is not dict:
        raise ValueError("invalid lease status JSON")
    problems = data.get("problems", [])
    if type(problems) is not list or not all(isinstance(problem, str) for problem in problems):
        raise ValueError("invalid lease status problems")
    lease_id = os.environ["LEASED_BUILD_ID"]
    lease_problem_prefixes = ("owner_unproven_kept:", "stale_heartbeat_live_owner:")
    for problem in problems:
        if any(problem.startswith(prefix) and problem[len(prefix):] == lease_id
               for prefix in lease_problem_prefixes):
            raise ValueError(problem)
        if not any(problem.startswith(prefix) and problem[len(prefix):]
                   for prefix in lease_problem_prefixes):
            raise ValueError(problem)
    rows = [r for r in data["leases"] if r.get("id") == os.environ["LEASED_BUILD_ID"]]
    if len(rows) != 1:
        raise ValueError("lease absent or ambiguous")
    row = rows[0]
    jobs = row["lease_size_cores"]
    if type(jobs) is not int or jobs < 1:
        raise ValueError("invalid grant")
    profile = dict(line.split("=", 1) for line in call(sys.argv[1], "host-profile").splitlines() if "=" in line)
    if profile.get("TARTCI_ROLE") in ("dedicated-builder", "dev-overflow"):
        cap = int(profile.get("TARTCI_AGENT_BUILD_CAP_CORES", "0"))
        # When the background share is full, TartCI grants a background request a
        # floor lease: floor is true and build_class is absent. It never gives an
        # interactive build one, and a check lease carries build_class "check".
        lease_class = row.get("build_class")
        if row.get("floor") is True and lease_class is None:
            lease_class = "background"
        if lease_class != "background" or cap < 1:
            raise ValueError("reserved host requires a background lease and a positive agent cap")
        jobs = min(jobs, cap)
    pid = os.getpid()
    for _ in range(64):
        parent, start = call("ps", "-p", str(pid), "-o", "ppid=", "-o", "lstart=").split(None, 1)
        # ps pads a one-digit day ("Jan  1"); tartci stores the time with single spaces.
        if pid == row.get("pid") and start.split() == str(row.get("process_start_time")).split():
            print(jobs)
            sys.exit(0)
        pid = int(parent)
        if pid <= 1:
            break
    raise ValueError("lease owner is not a live ancestor")
except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError) as error:
    print("held lease refused: " + str(error), file=sys.stderr)
sys.exit(75)
PYTHON
}
if [ "${1:-}" = --held-lease-jobs ]; then
  held_lease_jobs
  exit $?
fi

# --- Pre-lease refusals ---------------------------------------------------------
# Both run before a lease is requested, so a refused build never holds cores.
# The build-dir lock re-executes this script as the child of the lock holder;
# that child is marked with a private variable (unset at once, so it never leaks
# to a nested build) and skips straight to lease admission.
#
# Both are POSIX-only, like the CMake-side check. Under Git Bash on Windows a
# native python3 cannot re-execute this script: its `bash` can resolve to WSL,
# and the POSIX paths this script sees mean nothing to it.
case "$(uname -s 2>/dev/null)" in
  MINGW*|MSYS*|CYGWIN*) GOVERNED_POSIX_HOST=0 ;;
  *) GOVERNED_POSIX_HOST=1 ;;
esac
if [ "${_PULP_GOVERNED_BUILD_LOCKED:-}" = "1" ]; then
  unset _PULP_GOVERNED_BUILD_LOCKED
elif [ "${1:-}" != "--probe-jobs" ] && [ "$DRY_RUN" != "1" ] \
    && [ "$GOVERNED_POSIX_HOST" = "1" ]; then
  guard_py="$GOVERNED_REPO_ROOT/tools/ci/checkout_location_guard.py"
  lock_py="$GOVERNED_REPO_ROOT/tools/ci/build_dir_lock.py"
  if ! command -v python3 >/dev/null 2>&1; then
    log "python3 not found: skipping the checkout-location and build-dir lock checks"
  else
    # A checkout in /tmp, /private/tmp or $TMPDIR misses the shared ccache on
    # every compile. Exit 3 is the guard's refusal; anything else it prints is
    # a warning and the build proceeds.
    guard_rc=0
    if [ -f "$guard_py" ]; then
      python3 "$guard_py" --context governed-build "$GOVERNED_REPO_ROOT" || guard_rc=$?
    fi
    if [ "$guard_rc" -eq 3 ]; then exit 3; fi

    # Hold the build directory for the life of this build, or refuse and name
    # whoever already holds it. A holder's own descendants inherit the lock
    # (PULP_BUILD_DIR_LOCK_HELD), so a locked validation stage can still call
    # this wrapper for the same tree. Exit 75 is the refusal.
    if [ -f "$lock_py" ] && [ "$(basename "${1:-}")" = "cmake" ] && [ "${2:-}" = "--build" ] \
        && [ -n "${3:-}" ] && [ "${PULP_BUILD_DIR_LOCK:-1}" != "0" ]; then
      exec env _PULP_GOVERNED_BUILD_LOCKED=1 python3 "$lock_py" --no-wait --build-dir "$3" \
        -- bash "$GOVERNED_SCRIPT" "$@"
    fi
  fi
fi

# --- Tier-0 bound: min(cores, RAM_budget / 1.5 GiB), always >= 1 ---------------
# This is the no-tartci bound: it keeps a build from exhausting RAM, but on a
# big-RAM host the memory axis never binds and it degrades to the full core
# count. It is therefore NOT a saturation bound and must never be used as the
# response to a lease denial — a denial means cores are already spoken for, and
# tier-0 knows nothing about that. See denial handling below.
#
# Inside a tartci build VM there is no host profile, so this is the bound the
# gate build runs at. tartci sizes each guest from its VM lease (C vCPUs,
# (C-1) * 1536 * 4/3 MB of RAM, clamped to a floor and a ceiling), and that
# memory figure is the exact inverse of the formula below, so the guest lands on
# -j(C-1) unless the floor or ceiling moved it. The runner may also declare the
# lease it booted with as TARTCI_GUEST_CORES / TARTCI_GUEST_MEM_MB. A declared
# value can only NARROW the visible hardware, never widen it: a guest whose
# Virtualization config disagrees with its lease stays bounded by what it can
# actually see.
positive_int() {
  case "${1:-}" in ''|*[!0-9]*) return 1 ;; esac
  [ "$1" -ge 1 ] 2>/dev/null
}

TIER0_JOBS=""
TIER0_EXPLAIN=""

# Sets TIER0_JOBS and TIER0_EXPLAIN in the caller's shell.
compute_tier0() {
  local cores mem_kb mem_mb mem_jobs source="visible"
  cores="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
  [ "$cores" -ge 1 ] 2>/dev/null || cores=4
  # Physical RAM in MB (macOS + Linux); 0 → unknown → core-bound only.
  mem_mb=0
  if mem_bytes="$(sysctl -n hw.memsize 2>/dev/null)"; then
    mem_mb=$(( mem_bytes / 1024 / 1024 ))
  elif mem_kb="$(awk '/MemTotal/ {print $2; exit}' /proc/meminfo 2>/dev/null)"; then
    mem_mb=$(( mem_kb / 1024 ))
  fi
  if positive_int "${TARTCI_GUEST_CORES:-}"; then
    source="tartci guest lease"
    if [ "$TARTCI_GUEST_CORES" -lt "$cores" ]; then cores="$TARTCI_GUEST_CORES"; fi
  fi
  if positive_int "${TARTCI_GUEST_MEM_MB:-}"; then
    source="tartci guest lease"
    if [ "$mem_mb" -le 0 ] || [ "$TARTCI_GUEST_MEM_MB" -lt "$mem_mb" ]; then
      mem_mb="$TARTCI_GUEST_MEM_MB"
    fi
  fi
  local jobs="$cores" bound="cores"
  if [ "$mem_mb" -gt 0 ]; then
    # ~1.5 GiB per compile job, reserve ~25% for the OS/window server.
    mem_jobs=$(( mem_mb * 3 / 4 / 1536 ))
    [ "$mem_jobs" -lt 1 ] && mem_jobs=1
    if [ "$mem_jobs" -lt "$jobs" ]; then jobs="$mem_jobs"; bound="memory"; fi
  fi
  [ "$jobs" -ge 1 ] 2>/dev/null || jobs=1
  # Say which axis bound the result. A gate log that reads only "-j3" invites
  # the conclusion that the VM was mis-sized, when -j3 is simply what a
  # 3-vCPU guest can run.
  TIER0_EXPLAIN="cores=$cores mem_mb=$mem_mb ($source), bound by $bound"
  TIER0_JOBS="$jobs"
}

tier0_jobs() {
  compute_tier0
  echo "$TIER0_JOBS"
}

# Conservative floor for a leaseless build on a host whose lease store said no.
# Small enough to make progress without meaningfully adding to the load that
# caused the denial.
min_jobs() {
  local floor="${PULP_GOVERNED_BUILD_MIN_JOBS:-2}"
  [ "$floor" -ge 1 ] 2>/dev/null || floor=2
  echo "$floor"
}

# Cores tartci will actually grant a non-gate lease right now, or "" if unknown.
# Matches the key anywhere in the payload so both pretty-printed and compact
# --json output parse.
# Never fails: an unreadable store or an older schema yields "" (unknown), which
# the caller treats as no-capacity. `|| true` keeps `set -e` from killing the
# build over a lease-store hiccup.
available_cores() {
  local status avail
  status="$("$TARTCI_BIN" leases status --json 2>/dev/null)" || return 0
  avail="$(grep -o '"non_gate_available_cores"[[:space:]]*:[[:space:]]*[0-9][0-9]*' <<<"$status" \
    | grep -o '[0-9][0-9]*$' | sed -n 1p || true)"
  if [ -n "$avail" ]; then echo "$avail"; fi
  return 0
}

# Print who currently holds the host's cores, and whether each holder's process
# is still alive.
#
# A denial and a dead-looking holder can briefly look alike here. A denial is
# the governor working — the host really is busy. Current tartci reconciles
# owner identity under the store lock before every acquire, so a holder that
# was already dead could not consume the capacity used for this denial. A
# process can still die after that check and before this diagnostic snapshot.
#
# `alive=no` is the tell for that race, and it is the reason this prints the
# owning pid rather than only the core counts. The next acquire will reap that
# row before admission; no elapsed-time eviction or manual capacity override is
# needed.
#
# Diagnostics only: never fails, never changes the build's parallelism or its
# exit status.
log_lease_holders() {
  local status
  status="$("$TARTCI_BIN" leases status --json 2>/dev/null)" || return 0
  [ -n "$status" ] || return 0

  if command -v python3 >/dev/null 2>&1; then
    printf '%s' "$status" | python3 -c '
import json, os, sys

try:
    payload = json.load(sys.stdin)
except Exception:
    sys.exit(0)

leases = payload.get("leases") or []
capacity = payload.get("capacity") or {}
print("[governed-build] denial detail: used_cores=%s/%s non_gate_available=%s holders=%d"
      % (capacity.get("used_cores", "?"), capacity.get("total_cores", "?"),
         capacity.get("non_gate_available_cores", "?"), len(leases)))
stale = 0
for lease in leases:
    pid = lease.get("pid")
    alive = "unknown"
    if isinstance(pid, int) and pid > 0:
        try:
            os.kill(pid, 0)
            alive = "yes"
        except ProcessLookupError:
            alive = "no"
            stale += 1
        except PermissionError:
            alive = "yes"
    print("[governed-build]   holder id=%s kind=%s cores=%s owner=%s pid=%s alive=%s created=%s"
          % (lease.get("id", "?"), lease.get("command_kind", "?"),
             lease.get("lease_size_cores", "?"), lease.get("owner", "?"),
             pid, alive, lease.get("created_at", "?")))
if stale:
    print("[governed-build] %d holder(s) reference a process that no longer exists — "
          "the next acquire will reap them under the store lock before "
          "calculating capacity." % stale)
' >&2 || true
  else
    # No python3: dump whatever the human-readable view says. Less precise (no
    # liveness), but still names the holders instead of leaving the operator
    # with a bare "denied".
    "$TARTCI_BIN" leases status 2>/dev/null | sed 's/^/[governed-build]   /' >&2 || true
  fi
  return 0
}

find_tartci() {
  if [ -n "${PULP_TARTCI_BIN:-}" ] && [ -x "${PULP_TARTCI_BIN}" ]; then
    echo "${PULP_TARTCI_BIN}"; return 0
  fi
  command -v tartci 2>/dev/null || true
}

# Named capacity field from `tartci leases status --json`, or "" if unknown.
status_field() {
  grep -o "\"$2\"[[:space:]]*:[[:space:]]*[0-9][0-9]*" <<<"$1" \
    | grep -o '[0-9][0-9]*$' | sed -n 1p || true
}

# Value of KEY in `tartci host-profile` output ($1), or "".
profile_value() {
  awk -F= -v k="$2" '$1 == k {print $2; exit}' <<<"$1"
}

# The build class this invocation runs as: interactive (default) or background.
build_class() {
  case "${PULP_BUILD_CLASS:-interactive}" in
    background) echo background ;;
    *) echo interactive ;;
  esac
}

# Print the parallelism a build started now would most likely run at, without
# acquiring anything: `jobs=<N> grant=<lease|partial-lease|agent-floor|floor|tier0>`.
# It is a snapshot, so a caller may use it to decide whether a build is worth
# starting (the pre-push coverage build skips itself when this says the floor),
# never to size one. Always exits 0.
probe_jobs() {
  local profile status jobs avail floor_avail best grant partial fl
  local requested="${PULP_BUILD_JOBS:-}"
  if [ "${PULP_TARTCI_LEASES:-}" != "0" ]; then
    TARTCI_BIN="$(find_tartci)"
  fi
  if [ -n "$TARTCI_BIN" ] && profile="$("$TARTCI_BIN" host-profile 2>/dev/null)"; then
    jobs="$(awk -F= '/^PULP_BUILD_JOBS=/{print $2; exit}' <<<"$profile")"
    positive_int "$jobs" || jobs="$(tier0_jobs)"
    if positive_int "$requested" && [ "$requested" -lt "$jobs" ]; then jobs="$requested"; fi
    status="$("$TARTCI_BIN" leases status --json 2>/dev/null)" || status=""
    avail="$(status_field "$status" non_gate_available_cores)"
    floor_avail="$(status_field "$status" floor_available_cores)"
    if positive_int "$(profile_value "$profile" TARTCI_GOVERNOR_SCHEMA)"; then
      local class_avail
      if [ "$(build_class)" = "interactive" ]; then
        local ijobs
        ijobs="$(profile_value "$profile" TARTCI_INTERACTIVE_BUILD_JOBS)"
        if positive_int "$ijobs"; then
          jobs="$ijobs"
          if positive_int "$requested" && [ "$requested" -lt "$jobs" ]; then jobs="$requested"; fi
        fi
        class_avail="$(status_field "$status" interactive_available_cores)"
        floor_avail=""  # an interactive build is never floored
      else
        class_avail="$(status_field "$status" background_available_cores)"
      fi
      if [ -n "$class_avail" ]; then avail="$class_avail"; fi
    fi
    if positive_int "$avail" && [ "$avail" -ge "$jobs" ]; then
      best="$jobs"; grant="lease"
    else
      partial=0; fl=0
      if positive_int "$avail"; then partial="$avail"; fi
      if positive_int "$floor_avail"; then
        fl="$floor_avail"
        if [ "$fl" -gt "$jobs" ]; then fl="$jobs"; fi
      fi
      if [ "$partial" -ge "$fl" ] && [ "$partial" -ge 1 ]; then
        best="$partial"; grant="partial-lease"
      elif [ "$fl" -ge 1 ]; then
        best="$fl"; grant="agent-floor"
      else
        best="$(min_jobs)"; grant="floor"
      fi
    fi
  else
    compute_tier0
    best="$TIER0_JOBS"; grant="tier0"
    if positive_int "$requested" && [ "$requested" -lt "$best" ]; then best="$requested"; fi
  fi
  echo "jobs=$best grant=$grant"
}

# An explicit -j/--parallel on the build command is also a request, and the
# lower of it and PULP_BUILD_JOBS wins. Without this the command's own flag
# silently overrode the governed share in both directions: `cmake --build -j16`
# under a 6-core lease ran 16 jobs, and `-j4` reserved a profile-sized lease it
# never used while the log reported the profile size. The flag is rewritten to
# the final share just before the build runs (see rewrite_parallel_args).
explicit_jobs=""
explicit_parallel_flag=0
scan_parallel_args() {
  local prev="" arg value
  for arg in "$@"; do
    value=""
    case "$prev" in
      -j|--parallel) if positive_int "$arg"; then value="$arg"; fi ;;
    esac
    case "$arg" in
      -j|--parallel) explicit_parallel_flag=1 ;;
      -j[0-9]*) explicit_parallel_flag=1; value="${arg#-j}" ;;
      --parallel=*) explicit_parallel_flag=1; value="${arg#--parallel=}" ;;
    esac
    if positive_int "$value"; then
      if [ -z "$explicit_jobs" ] || [ "$value" -lt "$explicit_jobs" ]; then explicit_jobs="$value"; fi
    fi
    prev="$arg"
  done
}
scan_parallel_args "$@"

# A caller-set CMAKE_BUILD_PARALLEL_LEVEL is the same kind of request. This
# wrapper exports its own share under that name before running the build, which
# used to replace the caller's value, so `CMAKE_BUILD_PARALLEL_LEVEL=4` ran at
# the full lease. Read it here, before that export; a non-numeric value is
# ignored like any other invalid request.
caller_parallel_level="${CMAKE_BUILD_PARALLEL_LEVEL:-}"
if positive_int "$caller_parallel_level"; then
  if [ -z "$explicit_jobs" ] || [ "$caller_parallel_level" -lt "$explicit_jobs" ]; then
    explicit_jobs="$caller_parallel_level"
  fi
else
  caller_parallel_level=""
fi

TARTCI_BIN=""
if [ "${1:-}" = "--probe-jobs" ]; then
  probe_jobs
  exit 0
fi

if [ "$DRY_RUN" = "1" ]; then
  if positive_int "$explicit_jobs" && { ! positive_int "${PULP_BUILD_JOBS:-}" \
      || [ "$explicit_jobs" -lt "$PULP_BUILD_JOBS" ]; }; then
    dry_run_plan="$(PULP_BUILD_JOBS="$explicit_jobs" probe_jobs)"
  else
    dry_run_plan="$(probe_jobs)"
  fi
  printf 'governed-build dry-run receipt: %s command=' "$dry_run_plan"
  printf ' %q' "$@"
  printf '\n'
  exit 0
fi

LEASE_ID=""
TARTCI_BIN=""
HEARTBEAT_PID=""
unset PULP_GOVERNED_TARTCI_BIN

# --- live-build marker -------------------------------------------------------
#
# Shipyard's `local` mac backend builds IN THE CHECKOUT, and nothing tells you a
# validation run is using the tree you are about to edit. On 2026-08-16 an agent
# merged twice into a worktree while a validation build was live inside it; the
# run reached 11% in two hours and died on the lane's 7200s cap, reporting
# `Validation timed out` — which names the target and not the cause. Every piece
# of information needed was available and nothing prompted anyone to look.
#
# This marker is NOT the interrupted-build sentinel (`build-dir-sentinel.sh`) and
# cannot be folded into it. That one lives in the BUILD dir and answers "was this
# left mid-build", deliberately surviving SIGKILL — so it reads identically during
# a live build and after a killed one. That ambiguity is its design. This one
# answers the opposite question, "is a build running RIGHT NOW", and resolves the
# ambiguity by recording the pid: a reader probes it with kill(pid, 0), exactly as
# the lease-holder logging above does, so a marker left behind by a killed build
# is distinguishable from a live one rather than being indistinguishable by
# construction.
#
# It lives at the SOURCE-tree root, not the build dir, because the hazard is
# mutating the sources — a build dir can be wiped, a half-merged tree under a
# running CMake cannot be un-mutated.
BUILD_MARKER=""

write_build_marker() {
  local root
  root="$(git rev-parse --show-toplevel 2>/dev/null)" || return 0
  [ -n "$root" ] || return 0
  BUILD_MARKER="$root/.pulp-build-active"
  # Best-effort: an unwritable tree must never fail the build.
  {
    echo "pid=$$"
    echo "started_at=$(date -u +%Y-%m-%dT%H:%M:%SZ 2>/dev/null || echo unknown)"
    echo "started_epoch=$(date +%s 2>/dev/null || echo 0)"
    echo "jobs=${jobs:-unknown}"
    echo "lease=${LEASE_ID:-none}"
    echo "run_id=${GITHUB_RUN_ID:-}"
    echo "command=$*"
  } >"$BUILD_MARKER" 2>/dev/null || BUILD_MARKER=""
}

remove_build_marker() {
  [ -n "$BUILD_MARKER" ] && rm -f "$BUILD_MARKER" 2>/dev/null
  BUILD_MARKER=""
  return 0
}


# --- Lease heartbeat ----------------------------------------------------------
# tartci stamps a heartbeat when a lease is acquired and marks the lease stale
# once that stamp ages past the store's threshold (TARTCI_LEASE_STALE_SECS,
# default 300s). A compile set runs far longer than that, so acquisition's
# single stamp is not enough: `tartci status` reported
# `stale_heartbeat_live_owner` for a build whose owner PID and whole `cmake
# --build` descendant tree were alive and healthy (M5, 2026-08-15). Stale
# telemetry on a live owner is worse than none — it invites a controller or an
# operator to preempt a working build, or to size the host as if those cores
# were free.
#
# The refresh interval is deliberately a fraction of the threshold so two
# missed beats still do not read as stale.
HEARTBEAT_INTERVAL="${PULP_GOVERNED_BUILD_HEARTBEAT_SECS:-60}"

start_heartbeat() {
  # Only a lease this process actually holds may be refreshed. A leaseless
  # fallback has nothing to keep alive, and refreshing someone else's id would
  # hide a genuinely dead owner.
  [ -n "$LEASE_ID" ] && [ -n "$TARTCI_BIN" ] || return 0
  [ "$HEARTBEAT_INTERVAL" -ge 1 ] 2>/dev/null || return 0
  local parent=$$
  (
    # `sleep` runs in the BACKGROUND and is waited on, rather than being the
    # foreground child. bash defers a trapped signal until the current
    # foreground command returns, so a plain `while sleep N` refresher ignores
    # its own SIGTERM until the interval elapses — which made teardown of every
    # governed build block for up to one full interval. `wait` is
    # signal-interruptible, so this exits promptly.
    trap 'exit 0' TERM INT
    while :; do
      sleep "$HEARTBEAT_INTERVAL" &
      wait $! 2>/dev/null || exit 0
      # Watch the parent explicitly. SIGKILL skips the EXIT trap, so without
      # this the refresher would outlive the build and keep a lease looking
      # live forever — the exact inverse of the bug being fixed, and a harder
      # one to see because the telemetry would look correct.
      kill -0 "$parent" 2>/dev/null || exit 0
      "$TARTCI_BIN" leases heartbeat --id "$LEASE_ID" --json >/dev/null 2>&1 || true
    done
  ) >/dev/null 2>&1 &
  # The redirection above is load-bearing, not tidiness. A background child
  # inherits the caller's stdout, and a caller that runs this wrapper inside a
  # command substitution blocks until EVERY holder of that pipe closes it — so
  # an un-redirected refresher makes `out="$(governed-build.sh ...)"` hang for
  # a full heartbeat interval after the build already finished.
  HEARTBEAT_PID=$!
  log "heartbeat every ${HEARTBEAT_INTERVAL}s for lease id=$LEASE_ID"
}

stop_heartbeat() {
  if [ -n "$HEARTBEAT_PID" ]; then
    kill "$HEARTBEAT_PID" 2>/dev/null || true
    wait "$HEARTBEAT_PID" 2>/dev/null || true
    HEARTBEAT_PID=""
  fi
}

# One cleanup for both, and the ORDER is load-bearing.
#
# stop_heartbeat runs first so the refresher cannot re-stamp a lease id that
# has already been handed back. remove_build_marker runs before the release
# for the same reason in the other direction: the marker advertises a live
# build in this checkout, and it must not outlive the build it describes.
cleanup() {
  stop_heartbeat
  remove_build_marker
  if [ -n "$LEASE_ID" ] && [ -n "$TARTCI_BIN" ]; then
    "$TARTCI_BIN" leases release --id "$LEASE_ID" --json >/dev/null 2>&1 || true
    LEASE_ID=""
  fi
}
trap cleanup EXIT INT TERM

# Acquire a build-priority lease of $1 cores. Omit --mem-mb so tartci derives
# the build's memory from cores*per-job (the right estimate for a compile set).
acquire_lease() {
  "$TARTCI_BIN" leases acquire \
    --id "$LEASE_ID" --cores "$1" --priority build \
    --kind shipyard-local --owner "governed-build" --pid "$$" \
    --job-id "${GITHUB_RUN_ID:-}" --json >/dev/null 2>&1
}

# Ask for an agent-floor lease after an ordinary denial. tartci (with
# `agent_floor_cores` set in the host's fleet profile) answers a starved,
# non-gate build with a small lease that runs at a lower QoS and is not
# charged against any other lease's admission. The grant may be smaller than
# the request, so the build must use the size tartci reports, and it must run
# at the QoS tartci reports ("utility" or "background", per the host's
# `agent_floor_qos`): that is the condition under which the host agreed to
# oversubscribe cores. A floor grant without a recognised qos is background,
# which is what every tartci before the knob meant.
#
# Returns 0 and sets FLOOR_CORES / FLOOR_QOS only for a well-formed grant.
# Everything else is a denial: a host with the knob off (rc 75), a tartci too
# old to know the flag (argparse rc 2), or output this cannot parse. The caller
# then falls back exactly as it did before the floor existed.
FLOOR_CORES=""
FLOOR_QOS=""
acquire_floor_lease() {
  local out size
  FLOOR_CORES=""
  FLOOR_QOS=""
  local class_args=()
  if positive_int "${governor_schema:-}"; then class_args=(--class background); fi
  out="$("$TARTCI_BIN" leases acquire \
    --id "$LEASE_ID" --cores "$1" --priority build --allow-floor ${class_args[@]+"${class_args[@]}"} \
    --kind shipyard-local --owner "governed-build" --pid "$$" \
    --job-id "${GITHUB_RUN_ID:-}" --json 2>/dev/null)" || return 1
  grep -q '"ok"[[:space:]]*:[[:space:]]*true' <<<"$out" || return 1
  size="$(grep -o '"lease_size_cores"[[:space:]]*:[[:space:]]*[0-9][0-9]*' <<<"$out" \
    | grep -o '[0-9][0-9]*$' | sed -n 1p || true)"
  if ! positive_int "$size" || [ "$size" -gt "$1" ]; then
    # A grant this script cannot size must not run unbounded, and it must not
    # stay held either: hand it back and treat the attempt as a denial.
    "$TARTCI_BIN" leases release --id "$LEASE_ID" --json >/dev/null 2>&1 || true
    return 1
  fi
  FLOOR_CORES="$size"
  if grep -q '"floor"[[:space:]]*:[[:space:]]*true' <<<"$out"; then
    FLOOR_QOS="background"
    if grep -q '"qos"[[:space:]]*:[[:space:]]*"utility"' <<<"$out"; then
      FLOOR_QOS="utility"
    fi
  fi
  return 0
}

# Final attempt before a leaseless floor build. Sets jobs/qos on success and
# leaves LEASE_ID set; on failure clears LEASE_ID so no id is ever released or
# heartbeated that this process does not hold.
try_floor_lease() {
  # A floor lease is granted on condition of background QoS, which an
  # interactive build never runs at; it takes the leaseless floor instead.
  if [ "$BUILD_CLASS" = "interactive" ]; then
    LEASE_ID=""
    return 1
  fi
  if acquire_floor_lease "$1"; then
    jobs="$FLOOR_CORES"
    if [ -n "$FLOOR_QOS" ]; then
      qos="$FLOOR_QOS"
      FLOOR_GRANTED=1
      log "lease denied — acquired agent-floor lease id=$LEASE_ID cores=$jobs ($FLOOR_QOS QoS)"
    else
      log "lease denied — acquired id=$LEASE_ID cores=$jobs on the allow-floor retry"
    fi
    start_heartbeat
    return 0
  fi
  LEASE_ID=""
  return 1
}

# Class-aware acquire against a tartci that exports TARTCI_GOVERNOR_SCHEMA:
# `--class` plus `--min-cores` lets the store grant the largest share that fits
# (never more than asked), so no second status round-trip or retry is needed.
# Sets GRANTED_CORES on success; on denial clears LEASE_ID so nothing this
# process does not hold is ever heartbeated or released.
GRANTED_CORES=""
# Why the last class-aware acquire produced no usable lease. Every failure falls
# back the same way, but a denial is contention on the host while a tartci that
# errors, hangs, or answers garbage is a broken governor, and the log has to say
# which one the operator is looking at.
LEASE_FAIL_REASON=""
acquire_class_lease() {
  local class="$1" cores="$2" min="$3" wait="$4" out size rc errf err detail reason started took
  GRANTED_CORES=""
  LEASE_FAIL_REASON=""
  errf="$(mktemp "${TMPDIR:-/tmp}/governed-build-acquire.XXXXXX" 2>/dev/null)" || errf=""
  started=$SECONDS
  rc=0
  out="$("$TARTCI_BIN" leases acquire \
    --id "$LEASE_ID" --cores "$cores" --priority build --class "$class" \
    --min-cores "$min" --wait-secs "$wait" \
    --kind shipyard-local --owner "governed-build" --pid "$$" \
    --job-id "${GITHUB_RUN_ID:-}" --json 2>"${errf:-/dev/null}")" || rc=$?
  took=$((SECONDS - started))
  err=""
  if [ -n "$errf" ]; then
    err="$(cat "$errf" 2>/dev/null || true)"
    rm -f "$errf"
  fi
  if ! grep -q '"ok"[[:space:]]*:[[:space:]]*true' <<<"$out"; then
    reason="$(grep -o '"reason"[[:space:]]*:[[:space:]]*"[^"]*"' <<<"$out" | sed -n 1p \
      | sed 's/.*"\([^"]*\)"$/\1/' || true)"
    detail="$(awk 'NF {print; exit}' <<<"$err" | cut -c1-200)"
    if [ -n "$reason" ] || [ "$rc" = 75 ]; then
      LEASE_FAIL_REASON="denied by tartci after ${took}s (asked $cores, min $min, waited up to ${wait}s): ${reason:-no reason given}"
    elif [ "$rc" != 0 ]; then
      LEASE_FAIL_REASON="tartci leases acquire failed rc=$rc after ${took}s${detail:+: $detail}"
    else
      LEASE_FAIL_REASON="tartci leases acquire returned no grant after ${took}s${detail:+: $detail}"
    fi
    LEASE_ID=""
    return 1
  fi
  size="$(grep -o '"lease_size_cores"[[:space:]]*:[[:space:]]*[0-9][0-9]*' <<<"$out" \
    | grep -o '[0-9][0-9]*$' | sed -n 1p || true)"
  if ! positive_int "$size" || [ "$size" -gt "$cores" ]; then
    LEASE_FAIL_REASON="tartci granted an unusable size (lease_size_cores=${size:-missing}, asked $cores); handed it back"
    "$TARTCI_BIN" leases release --id "$LEASE_ID" --json >/dev/null 2>&1 || true
    LEASE_ID=""
    return 1
  fi
  GRANTED_CORES="$size"
  return 0
}

jobs=""
qos=""
FLOOR_GRANTED=0
BUILD_CLASS="$(build_class)"
if [ -n "${PULP_BUILD_CLASS:-}" ] && [ "${PULP_BUILD_CLASS}" != "$BUILD_CLASS" ]; then
  log "unknown PULP_BUILD_CLASS=${PULP_BUILD_CLASS}; running as $BUILD_CLASS"
fi
# A caller may request a lower cap (for example, `pulp build -j2`).  Apply it
# only after lease admission: it can reduce the granted share, never enlarge
# it.  The value is deliberately read before this script exports its own
# resolved PULP_BUILD_JOBS below.
requested_jobs="${PULP_BUILD_JOBS:-}"

if positive_int "$explicit_jobs"; then
  if ! positive_int "$requested_jobs" || [ "$explicit_jobs" -lt "$requested_jobs" ]; then
    requested_jobs="$explicit_jobs"
  fi
fi

if [ "${PULP_TARTCI_LEASES:-}" != "0" ]; then
  TARTCI_BIN="$(find_tartci)"
fi

profile=""
profile_rc=""
if [ -n "$TARTCI_BIN" ]; then
  profile_rc=0
  profile="$("$TARTCI_BIN" host-profile 2>/dev/null)" || profile_rc=$?
fi

if [ -n "${LEASED_BUILD_ID:-}" ] && jobs="$(held_lease_jobs)"; then
  export PULP_BUILD_JOBS="$jobs" PULP_TARTCI_LEASE_HELD=1
  qos=normal
elif [ -n "${PULP_GATE_CALLER_LEASE:-}" ]; then
  exit 75
elif [ "$profile_rc" = 0 ]; then
  # Child validation can exercise the exact lease implementation on which this
  # invocation relied, even when tartci was found outside the child's PATH.
  export PULP_GOVERNED_TARTCI_BIN="$TARTCI_BIN"
  # Host profile is available → size the lease from it.
  jobs="$(awk -F= '/^PULP_BUILD_JOBS=/{print $2; exit}' <<<"$profile")"
  qos="$(awk -F= '/^TARTCI_AGENT_QOS=/{print $2; exit}' <<<"$profile")"
  governor_schema="$(profile_value "$profile" TARTCI_GOVERNOR_SCHEMA)"
  if [ "$BUILD_CLASS" = "interactive" ]; then
    # Someone is waiting: never background QoS, whatever the host role says.
    qos="normal"
    ijobs="$(profile_value "$profile" TARTCI_INTERACTIVE_BUILD_JOBS)"
    if positive_int "$governor_schema" && positive_int "$ijobs"; then jobs="$ijobs"; fi
  elif positive_int "$governor_schema"; then
    bqos="$(profile_value "$profile" TARTCI_BACKGROUND_QOS)"
    if [ -n "$bqos" ]; then qos="$bqos"; fi
  fi
  [ -n "$jobs" ] && [ "$jobs" -ge 1 ] 2>/dev/null || jobs="$(tier0_jobs)"
  # Apply a caller's lower cap before admission so it does not reserve a
  # profile-sized lease that the build will never use. A cap can reduce the
  # requested share, never widen it; the store remains the authority.
  if [ -n "$requested_jobs" ] && [ "$requested_jobs" -ge 1 ] 2>/dev/null \
      && [ "$requested_jobs" -lt "$jobs" ]; then
    jobs="$requested_jobs"
    log "applying requested lower parallelism cap before lease admission -j$jobs"
  fi
  LEASE_ID="pulp-shipyard-local-$$-$(date +%s 2>/dev/null || echo 0)"
  admission_jobs="$jobs"
  if positive_int "$governor_schema" && [ "$BUILD_CLASS" = "interactive" ]; then
    # Interactive on a class-aware store: take whatever share fits now (down to
    # the host's interactive minimum), waiting briefly for that minimum rather
    # than falling to a background-QoS floor. Then a leaseless floor at
    # NORMAL QoS — still bounded, never throttled.
    imin="$(profile_value "$profile" TARTCI_INTERACTIVE_MIN_CORES)"
    positive_int "$imin" || imin=2
    [ "$imin" -le "$jobs" ] || imin="$jobs"
    iwait="${PULP_GOVERNED_BUILD_WAIT_SECS:-$(profile_value "$profile" TARTCI_INTERACTIVE_WAIT_SECS)}"
    case "$iwait" in ''|*[!0-9]*) iwait=90 ;; esac
    if acquire_class_lease interactive "$jobs" "$imin" "$iwait"; then
      jobs="$GRANTED_CORES"
      log "interactive lease acquired id=$LEASE_ID cores=$jobs (asked $admission_jobs, normal QoS)"
      start_heartbeat
    else
      jobs="$(min_jobs)"
      log "interactive lease not acquired: $LEASE_FAIL_REASON — proceeding leaseless at -j$jobs (normal QoS)"
      log_lease_holders
    fi
  elif positive_int "$governor_schema"; then
    # Background on a class-aware store: the largest share of the background
    # budget that fits, then the agent floor, then the leaseless floor.
    if acquire_class_lease background "$jobs" 1 0; then
      jobs="$GRANTED_CORES"
      log "background lease acquired id=$LEASE_ID cores=$jobs (asked $admission_jobs)"
      start_heartbeat
    else
      log "background lease not acquired: $LEASE_FAIL_REASON"
      LEASE_ID="pulp-shipyard-local-$$-$(date +%s 2>/dev/null || echo 0)"
      if try_floor_lease "$admission_jobs"; then
        :
      else
        jobs="$(min_jobs)"
        log "background lease denied — proceeding leaseless at -j$jobs (floor)"
        log_lease_holders
      fi
    fi
  elif acquire_lease "$jobs"; then
    log "lease acquired id=$LEASE_ID cores=$jobs (host profile)"
    start_heartbeat
  else
    # Denied: the host cannot spare the profile-sized lease right now. Back off
    # to what tartci says is actually free and ask again for that — a denial is
    # a report of real contention, so the retry must be sized from the store's
    # own capacity, never from this host's core count.
    avail="$(available_cores)"
    if [ -n "$avail" ] && [ "$avail" -ge 1 ] 2>/dev/null; then
      if [ "$avail" -lt "$jobs" ]; then jobs="$avail"; fi
      if acquire_lease "$jobs"; then
        log "lease denied at profile size — acquired id=$LEASE_ID cores=$jobs (available capacity)"
        start_heartbeat
      elif try_floor_lease "$admission_jobs"; then
        :
      else
        # Lost a race for the remaining cores.
        jobs="$(min_jobs)"
        log "lease denied at available capacity — proceeding leaseless at -j$jobs (floor)"
        log_lease_holders
      fi
    elif try_floor_lease "$admission_jobs"; then
      :
    else
      # Zero free cores, or the store did not report capacity. Either way this
      # host is not offering any, so take the floor and nothing more.
      jobs="$(min_jobs)"
      log "lease denied, no capacity reported — proceeding leaseless at -j$jobs (floor)"
      log_lease_holders
    fi
  fi
else
  # No tartci (build VM / plain checkout): bounded tier-0 parallelism. Called
  # directly rather than through $(...) so its explanation survives the call.
  compute_tier0
  jobs="$TIER0_JOBS"
  if [ "${PULP_TARTCI_LEASES:-}" = "0" ]; then
    why="leases disabled by PULP_TARTCI_LEASES=0"
  elif [ -z "$TARTCI_BIN" ]; then
    why="tartci not found"
  else
    why="$TARTCI_BIN host-profile failed rc=$profile_rc"
  fi
  log "no tartci host profile ($why) — bounded local build at -j$jobs [$TIER0_EXPLAIN]"
fi

# The no-profile and lease-denied fallbacks never pass through the admission
# branch above, so enforce the caller's lower cap here as well. This is a cap,
# never a widening: an invalid value is ignored and the safe bound remains.
if [ -n "$requested_jobs" ] && [ "$requested_jobs" -ge 1 ] 2>/dev/null \
    && [ "$requested_jobs" -lt "$jobs" ]; then
  jobs="$requested_jobs"
  log "applying requested lower parallelism cap -j$jobs"
fi

# A denied background build ran below a granted floor lease: `taskpolicy -b`
# also throttles disk reads, and on a host that is never idle such a run hardly
# moves (one list generator got 16 s of CPU in 17 minutes). The host names the
# QoS a floor build may have, so use it with and without a lease.
if [ "$qos" = "background" ] && [ -z "$LEASE_ID" ] \
    && [ "$(profile_value "$profile" TARTCI_AGENT_FLOOR_QOS)" = "utility" ]; then
  qos=utility
  log "leaseless floor runs at the host's floor QoS (utility)"
fi

export CMAKE_BUILD_PARALLEL_LEVEL="$jobs"

# Rewrite the command's own -j/--parallel value to the governed share, so the
# flag can neither exceed the lease nor go unbounded (a bare `--parallel` or
# `-j` with no count). Arguments are otherwise passed through unchanged.
rewritten_args=()
rewrite_parallel_args() {
  local i=0 n=$# arg next
  local -a in=("$@")
  rewritten_args=()
  while [ "$i" -lt "$n" ]; do
    arg="${in[$i]}"
    next="${in[$((i + 1))]:-}"
    case "$arg" in
      -j|--parallel)
        rewritten_args+=("$arg" "$jobs")
        if positive_int "$next"; then i=$((i + 1)); fi ;;
      -j[0-9]*) rewritten_args+=("-j$jobs") ;;
      --parallel=*) rewritten_args+=("--parallel=$jobs") ;;
      *) rewritten_args+=("$arg") ;;
    esac
    i=$((i + 1))
  done
}
if [ "$explicit_parallel_flag" = "1" ]; then
  rewrite_parallel_args "$@"
  set -- "${rewritten_args[@]}"
  log "build command's own parallelism flag set to the governed share -j$jobs"
fi
export CTEST_PARALLEL_LEVEL="$jobs"
# Cargo does not consume CMake's parallel-level variables. Export the same
# governed share explicitly so Rust custom targets cannot fan out across every
# host core inside an otherwise bounded CMake build.
export CARGO_BUILD_JOBS="$jobs"

# Name an unresolvable build command before running it.
#
# A Shipyard dispatch runs in a NON-INTERACTIVE login shell, which does not read
# the interactive profile that puts /opt/homebrew/bin on PATH. `cmake` then does
# not resolve, and under the taskpolicy branch below the failure surfaces as
# `taskpolicy: posix_spawn: No such file or directory` — a message that names
# neither the missing tool nor PATH, and reads like a build failure rather than a
# host misconfiguration. That killed a real validation run on 2026-08-15.
#
# Probing the caller's own shell is what makes this class hard to see: an
# interactive probe resolves `cmake` fine and reports the mode cannot recur while
# the dispatch shell still cannot find it. This check runs in the shell that will
# actually spawn the command, so it cannot give that false pass.
case "$1" in
  */*) [ -x "$1" ] || { log "build command not executable: $1"; exit 127; } ;;
  *)
    if ! command -v "$1" >/dev/null 2>&1; then
      log "build command not found on PATH: $1"
      log "PATH=$PATH"
      log "A Shipyard dispatch runs a non-interactive login shell, which does not"
      log "read an interactive profile — /opt/homebrew/bin is a common omission."
      exit 127
    fi
    ;;
esac

# Run the build as a CHILD (not exec) so the EXIT trap fires and the lease is
# released even on failure. Background QoS on laptop-class hosts keeps a shared
# machine's UI responsive (taskpolicy only re-prioritizes; the -j cap above is
# the real bound).
# Record the machine's state alongside the build's, so a failure carries the
# evidence needed to tell "your diff is broken" from "the host was melting".
#
# Without it the two are indistinguishable, and the tempting reading is the
# wrong one. Measured cases: an installed-SDK matrix that timed out at 1200s
# under load 163 and passed in 646s on the SAME commit once the host was quiet;
# a mac lane reporting `Stage 'configure' failed` after 3382s in configure —
# normally minutes — while GitHub's check passed on that same commit. Each of
# those cost a full diagnosis cycle, and the natural next step ("my change
# broke configure") sends someone editing correct code.
#
# The floor case matters most. Parallelism is negotiated ONCE, at startup, so a
# build that starts while the host is busy stays pinned at the floor for its
# entire life even after the host goes quiet — which is how a build that fits
# the cap on a quiet machine blows through it anyway.
load_average() {
  local raw
  if [ -r /proc/loadavg ]; then
    cut -d' ' -f1-3 < /proc/loadavg
    return
  fi
  # macOS: `vm.loadavg` prints `{ 1.23 4.56 7.89 }`.
  if raw="$(sysctl -n vm.loadavg 2>/dev/null)" && [ -n "$raw" ]; then
    echo "$raw" | tr -d '{}' | awk '{print $1, $2, $3}'
    return
  fi
  echo "unknown"
}

start_load="$(load_average)"
start_epoch="$(date +%s 2>/dev/null || echo 0)"

# Record the build in Shipyard's metrics store, so "is this build slower than
# usual on this host?" is a `shipyard metrics watch --project pulp` query rather
# than a guess. record_build_metric.sh owns the contract (shared with the
# `pulp build` CLI) and is best-effort, silent, and returns immediately.
record_build_metric() {
  local rc="$1" grant prev="" arg
  shift
  local -a fields=()
  for arg in "$@"; do
    if [ "$prev" = "--target" ] || [ "$prev" = "-t" ]; then fields+=(--target "$arg"); fi
    prev="$arg"
  done
  if [ "$FLOOR_GRANTED" = "1" ]; then grant="agent-floor"
  elif [ -n "$LEASE_ID" ]; then grant="lease"
  elif [ -n "$TARTCI_BIN" ]; then grant="floor"
  else grant="tier0"; fi
  bash "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/record_build_metric.sh" --provider governed-build \
    --start "$start_epoch" --end "$(date +%s 2>/dev/null || echo 0)" --exit-code "$rc" \
    --jobs "$jobs" --grant "$grant" ${fields[@]+"${fields[@]}"} >/dev/null 2>&1 </dev/null || true
  return 0
}

write_build_marker "$@"

rc=0
# An agent-floor lease is granted ON CONDITION of its QoS, so it ignores the
# PULP_TARTCI_TASKPOLICY=0 opt-out that applies to an ordinary lease.
if [ "$FLOOR_GRANTED" = "1" ] && [ "$qos" = "utility" ] \
    && command -v taskpolicy >/dev/null 2>&1; then
  taskpolicy -c utility "$@" || rc=$?
elif [ "$FLOOR_GRANTED" = "1" ] && command -v taskpolicy >/dev/null 2>&1; then
  taskpolicy -b "$@" || rc=$?
elif [ "$qos" = "background" ] && command -v taskpolicy >/dev/null 2>&1 \
    && [ "${PULP_TARTCI_TASKPOLICY:-}" != "0" ]; then
  taskpolicy -b "$@" || rc=$?
elif [ "$qos" = "utility" ] && command -v taskpolicy >/dev/null 2>&1 \
    && [ "${PULP_TARTCI_TASKPOLICY:-}" != "0" ]; then
  taskpolicy -c utility "$@" || rc=$?
else
  "$@" || rc=$?
fi

record_build_metric "$rc" "$@"

if [ "$rc" -ne 0 ]; then
  end_epoch="$(date +%s 2>/dev/null || echo 0)"
  elapsed=$(( end_epoch - start_epoch ))
  cores="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 0)"
  floor="$(min_jobs)"
  log "build failed rc=$rc after ${elapsed}s"
  log "  host: cores=$cores load(start)=[$start_load] load(now)=[$(load_average)]"
  log "  build: -j$jobs (floor=$floor) lease=${LEASE_ID:-none}"
  # One-minute load is the first field; compare it against the core count.
  now_one="$(load_average | awk '{print $1}')"
  contended=0
  if [ "$jobs" = "$floor" ]; then contended=1; fi
  if [ "$cores" -gt 0 ] 2>/dev/null && [ "$now_one" != "unknown" ]; then
    if awk -v l="$now_one" -v c="$cores" 'BEGIN { exit !(l > c * 1.5) }'; then
      contended=1
    fi
  fi
  if [ "$contended" -eq 1 ]; then
    log "  VERDICT: the host was contended (build pinned at the parallelism"
    log "  floor and/or load well above core count). Confirm against a quiet"
    log "  host before concluding the diff is at fault — this signature has"
    log "  passed on re-run with no code change."
  fi
fi
exit "$rc"
