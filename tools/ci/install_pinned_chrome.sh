#!/usr/bin/env bash
# Installs the pinned Chrome for Testing build the browser-capture suites run
# against and exports its executable as PULP_DESIGN_BROWSER through
# $GITHUB_ENV. The body below is the required macOS build job's step of the
# same purpose, byte for byte (test_build_workflow.py checks that), so the
# hosted browser-capture job and the gate install the same browser.
set -euo pipefail
chrome_root="$RUNNER_TEMP/pulp-chrome-for-testing-151.0.7922.47"
chrome="$chrome_root/chrome-mac-arm64/Google Chrome for Testing.app/Contents/MacOS/Google Chrome for Testing"
if [ ! -x "$chrome" ]; then
  archive="$RUNNER_TEMP/chrome-mac-arm64.zip"
  expected=9529990b6afd9867a862c7a5bff2a4a8eef84614d910acac22e4c5fa5c24daee
  # A tartci gate VM may carry the pinned archive in a read-only host
  # artifact cache, named by the digest pinned here. Its bytes are
  # checked against that digest like a download; a missing or
  # mismatched entry falls back to the network.
  blob="${TARTCI_ARTIFACT_CACHE:-}/sha256/$expected"
  source=network
  if [ -n "${TARTCI_ARTIFACT_CACHE:-}" ] && [ -f "$blob" ] \
      && cp "$blob" "$archive" \
      && [ "$(shasum -a 256 "$archive" | awk '{print $1}')" = "$expected" ]; then
    source=cache
  else
    # A gate VM has lost DNS for storage.googleapis.com, or had the
    # transfer reset, for tens of seconds at a time, failing the
    # required macos check before the build started. Plain `--retry`
    # treats neither a resolve failure (exit 6) nor a receive reset
    # (exit 56) as transient, so they must be named with
    # `--retry-all-errors`; the SHA-256 check below still rejects any
    # bad bytes a retried transfer could leave behind.
    curl --fail --location --retry 8 --retry-all-errors --retry-delay 15 \
      --connect-timeout 30 --output "$archive" \
      https://storage.googleapis.com/chrome-for-testing-public/151.0.7922.47/mac-arm64/chrome-mac-arm64.zip
  fi
  echo "gate-artifact: chrome source=$source bytes=$(wc -c < "$archive" | tr -d ' ')"
  actual=$(shasum -a 256 "$archive" | awk '{print $1}')
  [ "$actual" = "$expected" ] || { echo "Chrome archive SHA-256 mismatch" >&2; exit 1; }
  mkdir -p "$chrome_root"
  unzip -q "$archive" -d "$chrome_root"
fi
[ -x "$chrome" ] || { echo "Chrome executable missing after verified extraction" >&2; exit 1; }
echo "PULP_DESIGN_BROWSER=$chrome" >> "$GITHUB_ENV"
