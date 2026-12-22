// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { createHash } from "node:crypto";
import { chmod, mkdir, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { PassThrough } from "node:stream";
import test from "node:test";
import { fileURLToPath, pathToFileURL } from "node:url";

import {
  browserProcessIdentity,
  CdpPipe,
  createBrowserCustody,
  createEmptyProfile,
  GUARDIAN_CUSTODY_MIN_TIMEOUT_MS,
  guardianCustodyTimeoutMs,
  launchBrowser,
  recoverStaleBrowserProfiles,
  resolveOwnedBrowserIdentity,
  terminateBrowser,
  headlessModeArguments,
} from "./browser_process.mjs";

function processExists(pid) {
  try {
    process.kill(pid, 0);
    return true;
  } catch (error) {
    return error?.code === "EPERM";
  }
}

async function waitFor(
  predicate, timeoutMs = 5000, what = "browser lifecycle condition") {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (await predicate()) return;
    await new Promise((resolve) => setTimeout(resolve, 25));
  }
  throw new Error(`timed out waiting for ${what}`);
}

// A detached stand-in for a launched browser: its own process group, deaf to
// the grace signal, so only a completed escalation can remove it.
async function spawnDetachedStandIn() {
  const child = spawn(
    process.execPath,
    ["-e", "process.on('SIGTERM', () => {}); setInterval(() => {}, 60000);"],
    { detached: true, stdio: ["ignore", "ignore", "ignore"] });
  await new Promise((resolve, reject) => {
    child.once("spawn", resolve);
    child.once("error", reject);
  });
  // The assertions below are about a process going away. Prove the probe can
  // see this one while it is running, or "gone" means only that it never ran.
  assert.equal(processExists(child.pid), true);
  return child;
}

async function processGroupId(pid) {
  return await new Promise((resolve, reject) => {
    const child = spawn("/bin/ps", ["-p", String(pid), "-o", "pgid="], {
      stdio: ["ignore", "pipe", "ignore"],
    });
    let output = "";
    child.stdout.on("data", (chunk) => { output += String(chunk); });
    child.once("error", reject);
    child.once("exit", (code) => {
      if (code !== 0) reject(new Error(`ps exited ${code}`));
      else resolve(Number(output.trim()));
    });
  });
}

test("browser guardian closes an exact detached tree after abrupt owner death",
  { skip: process.platform === "win32" }, async () => {
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-owned");
    const nextProfile = path.join(root, "pulp-browser-capture-next");
    const fakeBrowser = path.join(root, "fake-browser.sh");
    const ownerScript = path.join(root, "owner.mjs");
    let owner;
    let browserPid = 0;
    let rendererPid = 0;
    try {
      await writeFile(fakeBrowser, `#!/bin/sh
profile=""
for arg in "$@"; do
  case "$arg" in
    --user-data-dir=*) profile="\${arg#--user-data-dir=}" ;;
  esac
done
test -n "$profile" || exit 64
printf '%s\\n' "$$" > "$profile/browser.pid"
/bin/sh -c 'trap "" TERM; while :; do sleep 1; done' &
printf '%s\\n' "$!" > "$profile/renderer.pid"
printf '{"id":1,"result":{}}\\000' >&4
while :; do printf 'browser diagnostic\n' >&2; sleep 0.05; done
`, "utf8");
      await chmod(fakeBrowser, 0o700);

      const moduleUrl = pathToFileURL(path.join(
        path.dirname(fileURLToPath(import.meta.url)), "browser_process.mjs"));
      await writeFile(ownerScript, `
import { createEmptyProfile, launchBrowser } from ${JSON.stringify(moduleUrl.href)};
const profile = process.argv[2];
const browser = process.argv[3];
await createEmptyProfile(profile);
await launchBrowser(browser, profile, 2000);
await import("node:fs/promises").then(({writeFile}) =>
  writeFile(process.argv[4], "ready\\n"));
setInterval(() => {}, 1000);
`, "utf8");

      const ready = path.join(root, "ready");
      owner = spawn(process.execPath, [ownerScript, profile, fakeBrowser, ready], {
        stdio: "ignore",
      });
      await waitFor(async () => {
        try {
          await readFile(ready);
          await readFile(path.join(profile, "renderer.pid"));
          return true;
        } catch {
          return false;
        }
      });
      browserPid = Number((await readFile(
        path.join(profile, "browser.pid"), "utf8")).trim());
      rendererPid = Number((await readFile(
        path.join(profile, "renderer.pid"), "utf8")).trim());
      assert.equal(processExists(browserPid), true);
      assert.equal(processExists(rendererPid), true);

      owner.kill("SIGKILL");
      await waitFor(() => !processExists(browserPid) && !processExists(rendererPid));

      // The killed owner could not remove its profile. A later public capture
      // removes only the profile whose marker proves both stale ownership and
      // the exact browser identity; it never scans or kills generic Chrome.
      await createEmptyProfile(nextProfile);
      await assert.rejects(readFile(profile), { code: "ENOENT" });
    } finally {
      owner?.kill("SIGKILL");
      if (browserPid) {
        try { process.kill(-browserPid, "SIGKILL"); } catch {}
      }
      await rm(root, { recursive: true, force: true });
    }
  });

test("browser guardian starts without inheriting a caller home",
  { skip: process.platform === "win32" }, async () => {
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-no-home");
    const fakeBrowser = path.join(root, "fake-browser.sh");
    let launched;
    let browserPid = 0;
    const previous = new Map([
      ["HOME", process.env.HOME],
      ["XDG_CACHE_HOME", process.env.XDG_CACHE_HOME],
      ["XDG_CONFIG_HOME", process.env.XDG_CONFIG_HOME],
      ["XDG_DATA_HOME", process.env.XDG_DATA_HOME],
    ]);
    try {
      await writeFile(fakeBrowser, `#!/bin/sh
profile=""
for arg in "$@"; do
  case "$arg" in
    --user-data-dir=*) profile="\${arg#--user-data-dir=}" ;;
  esac
done
test -n "$profile" || exit 64
test -n "$HOME" || exit 65
case "$HOME" in "$profile"/*) ;; *) exit 66 ;; esac
test -d "$XDG_CACHE_HOME" || exit 67
printf '%s\\n' "$$" > "$profile/browser.pid"
printf '{"id":1,"result":{}}\\000' >&4
while :; do sleep 1; done
`, "utf8");
      await chmod(fakeBrowser, 0o700);
      for (const key of previous.keys()) delete process.env[key];
      await createEmptyProfile(profile);
      launched = await launchBrowser(fakeBrowser, profile, 2000);
      browserPid = Number((await readFile(
        path.join(profile, "browser.pid"), "utf8")).trim());
      assert.equal(processExists(browserPid), true);
    } finally {
      if (launched?.child) await terminateBrowser(launched.child);
      for (const [key, value] of previous) {
        if (value === undefined) delete process.env[key];
        else process.env[key] = value;
      }
      await rm(root, { recursive: true, force: true });
    }
  });

test("normal termination kills a SIGTERM-resistant browser helper",
  { skip: process.platform === "win32" }, async () => {
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-owned");
    const fakeBrowser = path.join(root, "fake-browser.sh");
    let launched;
    let browserPid = 0;
    let rendererPid = 0;
    try {
      await writeFile(fakeBrowser, `#!/bin/sh
profile=""
for arg in "$@"; do
  case "$arg" in
    --user-data-dir=*) profile="\${arg#--user-data-dir=}" ;;
  esac
done
test -n "$profile" || exit 64
printf '%s\\n' "$$" > "$profile/browser.pid"
/bin/sh -c 'trap "" TERM; while :; do sleep 1; done' &
printf '%s\\n' "$!" > "$profile/renderer.pid"
printf '{"id":1,"result":{}}\\000' >&4
while :; do sleep 1; done
`, "utf8");
      await chmod(fakeBrowser, 0o700);
      await createEmptyProfile(profile);
      launched = await launchBrowser(fakeBrowser, profile, 2000);
      browserPid = Number((await readFile(
        path.join(profile, "browser.pid"), "utf8")).trim());
      rendererPid = Number((await readFile(
        path.join(profile, "renderer.pid"), "utf8")).trim());
      assert.notEqual(browserPid, launched.child.pid);
      assert.equal(processExists(launched.child.pid), true);
      assert.equal(await processGroupId(launched.child.pid), launched.child.pid);
      assert.equal(await processGroupId(browserPid), launched.child.pid);
      assert.equal(await processGroupId(rendererPid), launched.child.pid);

      // Reproduce the mutation: the group receives its grace signal, Chromium
      // exits, and a renderer ignores it. The stable custody anchor deliberately
      // survives until verified cleanup escalates for the complete group.
      process.kill(-launched.child.pid, "SIGTERM");
      await waitFor(() => !processExists(browserPid));
      assert.equal(processExists(rendererPid), true);
      assert.equal(processExists(launched.child.pid), true);
      await terminateBrowser(launched.child);
      await waitFor(() => !processExists(launched.child.pid) &&
        !processExists(browserPid) && !processExists(rendererPid));
    } finally {
      if (launched?.child) await terminateBrowser(launched.child);
      if (launched?.child?.pid) {
        try { process.kill(-launched.child.pid, "SIGKILL"); } catch {}
      }
      await rm(root, { recursive: true, force: true });
    }
  });

test("normal termination ends the grace once only the custody anchor is left",
  { skip: process.platform === "win32" }, async () => {
    // The anchor that leads the group waits out SIGTERM by design. A browser
    // and helper that exit on it leave only the anchor, and teardown used to
    // wait out the whole 1.5 s grace for a group that could not empty.
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-prompt-grace");
    const fakeBrowser = path.join(root, "fake-browser.sh");
    let launched;
    try {
      await writeFile(fakeBrowser, `#!/bin/sh
profile=""
for arg in "$@"; do
  case "$arg" in
    --user-data-dir=*) profile="\${arg#--user-data-dir=}" ;;
  esac
done
test -n "$profile" || exit 64
/bin/sh -c 'while :; do sleep 1; done' &
printf '%s\\n' "$!" > "$profile/renderer.pid"
printf '{"id":1,"result":{}}\\000' >&4
while :; do sleep 1; done
`, "utf8");
      await chmod(fakeBrowser, 0o700);
      await createEmptyProfile(profile);
      launched = await launchBrowser(fakeBrowser, profile, 2000);
      const rendererPid = Number((await readFile(
        path.join(profile, "renderer.pid"), "utf8")).trim());
      assert.equal(await processGroupId(rendererPid), launched.child.pid);
      const started = Date.now();
      await terminateBrowser(launched.child);
      const elapsed = Date.now() - started;
      await waitFor(() => !processExists(launched.child.pid) &&
        !processExists(rendererPid), 2000, "the browser group to be reaped");
      assert.ok(elapsed < 1400,
        `teardown took ${elapsed}ms; the grace outlived every process it was for`);
    } finally {
      if (launched?.child?.pid) {
        try { process.kill(-launched.child.pid, "SIGKILL"); } catch {}
      }
      await rm(root, { recursive: true, force: true });
    }
  });

test("normal termination still grants the grace to a helper that is exiting",
  { skip: process.platform === "win32" }, async () => {
    // Ending the grace early must wait for every process but the anchor: a
    // helper that takes a moment to exit cleanly on SIGTERM must finish
    // before anything escalates to SIGKILL.
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-graceful-helper");
    const fakeBrowser = path.join(root, "fake-browser.sh");
    let launched;
    try {
      await writeFile(fakeBrowser, `#!/bin/sh
profile=""
for arg in "$@"; do
  case "$arg" in
    --user-data-dir=*) profile="\${arg#--user-data-dir=}" ;;
  esac
done
test -n "$profile" || exit 64
/bin/sh -c 'trap "sleep 0.4; echo done > \\"$1/graceful\\"; exit 0" TERM; while :; do sleep 0.1; done' helper "$profile" &
printf '%s\\n' "$!" > "$profile/renderer.pid"
printf '{"id":1,"result":{}}\\000' >&4
while :; do sleep 1; done
`, "utf8");
      await chmod(fakeBrowser, 0o700);
      await createEmptyProfile(profile);
      launched = await launchBrowser(fakeBrowser, profile, 2000);
      const rendererPid = Number((await readFile(
        path.join(profile, "renderer.pid"), "utf8")).trim());
      assert.equal(await processGroupId(rendererPid), launched.child.pid);
      await terminateBrowser(launched.child);
      await waitFor(() => !processExists(launched.child.pid) &&
        !processExists(rendererPid), 2000, "the browser group to be reaped");
      assert.equal(
        (await readFile(path.join(profile, "graceful"), "utf8")).trim(), "done",
        "the helper was killed before its SIGTERM handler finished");
    } finally {
      if (launched?.child?.pid) {
        try { process.kill(-launched.child.pid, "SIGKILL"); } catch {}
      }
      await rm(root, { recursive: true, force: true });
    }
  });

test("pre-ready browser exit preserves custody of a surviving helper",
  { skip: process.platform === "win32" }, async () => {
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-pre-ready-exit");
    const fakeBrowser = path.join(root, "fake-browser.sh");
    let anchorPid = 0;
    let browserPid = 0;
    let helperPid = 0;
    try {
      await writeFile(fakeBrowser, `#!/bin/sh
profile=""
for arg in "$@"; do
  case "$arg" in
    --user-data-dir=*) profile="\${arg#--user-data-dir=}" ;;
  esac
done
test -n "$profile" || exit 64
printf '%s\\n' "$$" > "$profile/browser.pid"
/bin/sh -c 'trap "" TERM; while :; do sleep 1; done' &
printf '%s\\n' "$!" > "$profile/helper.pid"
exit 72
`, "utf8");
      await chmod(fakeBrowser, 0o700);
      await createEmptyProfile(profile);
      await assert.rejects(
        launchBrowser(fakeBrowser, profile, 2000, (child) => {
          anchorPid = child.pid;
        }),
        /browser exited before CDP was ready/);
      browserPid = Number((await readFile(
        path.join(profile, "browser.pid"), "utf8")).trim());
      helperPid = Number((await readFile(
        path.join(profile, "helper.pid"), "utf8")).trim());
      assert.equal(processExists(anchorPid), false);
      assert.equal(processExists(browserPid), false);
      assert.equal(processExists(helperPid), false);
    } finally {
      if (anchorPid) {
        try { process.kill(-anchorPid, "SIGKILL"); } catch {}
      }
      await rm(root, { recursive: true, force: true });
    }
  });

test("stale recovery refuses a browser whose identity does not match",
  { skip: process.platform === "win32" }, async () => {
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-unrelated");
    let browser;
    try {
      await createEmptyProfile(profile);
      browser = spawn(
        "/bin/sh", ["-c", "while :; do sleep 1; done", "--",
          `--user-data-dir=${profile}`],
        { detached: true, stdio: "ignore" });
      await waitFor(() => processExists(browser.pid));
      await writeFile(path.join(profile, ".pulp-browser-owner-v1.json"),
        `${JSON.stringify({
          schema: "pulp-browser-owner-v1",
          owner_pid: 2147483647,
          owner_identity_sha256: "0".repeat(64),
          browser_pid: browser.pid,
          browser_identity_sha256: "0".repeat(64),
        })}\n`, "utf8");

      assert.equal(await recoverStaleBrowserProfiles(root), 0);
      assert.equal(processExists(browser.pid), true);
      assert.equal(await readFile(
        path.join(profile, ".pulp-browser-owner-v1.json"), "utf8") !== "", true);
    } finally {
      if (browser?.pid && processExists(browser.pid)) {
        try { process.kill(-browser.pid, "SIGKILL"); } catch {}
      }
      await rm(root, { recursive: true, force: true });
    }
  });

test("stale recovery requires an exact browser profile argument",
  { skip: process.platform === "win32" }, async () => {
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-owned");
    const otherProfile = `${profile}-extra`;
    let browser;
    try {
      await createEmptyProfile(profile);
      browser = spawn(
        "/bin/sh", ["-c", "while :; do sleep 1; done", "--",
          `--user-data-dir=${otherProfile}`],
        { detached: true, stdio: "ignore" });
      await waitFor(() => processExists(browser.pid));
      let identity = "";
      await waitFor(async () => {
        identity = await browserProcessIdentity(browser.pid);
        return identity.includes("--user-data-dir=");
      });
      await writeFile(path.join(profile, ".pulp-browser-owner-v1.json"),
        `${JSON.stringify({
          schema: "pulp-browser-owner-v1",
          owner_pid: 2147483647,
          owner_identity_sha256: "0".repeat(64),
          browser_pid: browser.pid,
          browser_identity_sha256:
            createHash("sha256").update(identity).digest("hex"),
        })}\n`, "utf8");

      assert.equal(await recoverStaleBrowserProfiles(root), 0);
      assert.equal(processExists(browser.pid), true);
    } finally {
      if (browser?.pid && processExists(browser.pid)) {
        try { process.kill(-browser.pid, "SIGKILL"); } catch {}
      }
      await rm(root, { recursive: true, force: true });
    }
  });

test("stale recovery reaches an exact owner beyond 64 unrecoverable profiles",
  { skip: process.platform === "win32" }, async () => {
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-stale");
    let browser;
    try {
      for (let index = 0; index < 70; index++) {
        await mkdir(path.join(
          root, `pulp-browser-capture-junk-${String(index).padStart(3, "0")}`));
      }
      await createEmptyProfile(profile);
      browser = spawn(
        "/bin/sh", ["-c", "while :; do sleep 1; done", "--",
          `--user-data-dir=${profile}`],
        { detached: true, stdio: "ignore" });
      await waitFor(() => processExists(browser.pid));
      let identity = "";
      await waitFor(async () => {
        identity = await browserProcessIdentity(browser.pid);
        return identity.includes("--user-data-dir=");
      });
      await writeFile(path.join(profile, ".pulp-browser-owner-v1.json"),
        `${JSON.stringify({
          schema: "pulp-browser-owner-v1",
          owner_pid: 2147483647,
          owner_identity_sha256: "0".repeat(64),
          browser_pid: browser.pid,
          browser_identity_sha256:
            createHash("sha256").update(identity).digest("hex"),
        })}\n`, "utf8");

      assert.equal(await recoverStaleBrowserProfiles(root), 1);
      await waitFor(() => !processExists(browser.pid));
      await assert.rejects(readFile(profile), { code: "ENOENT" });
    } finally {
      if (browser?.pid && processExists(browser.pid)) {
        try { process.kill(-browser.pid, "SIGKILL"); } catch {}
      }
      await rm(root, { recursive: true, force: true });
    }
  });

test("terminating a launch that never recorded custody closes its group",
  { skip: process.platform === "win32" }, async () => {
    const child = await spawnDetachedStandIn();
    try {
      // No guardian ever took custody of this child, which is the state every
      // launch passes through between spawn and the ownership marker. Cleanup
      // there still owns the process, so it may not return leaving it running.
      await terminateBrowser(child);
      await waitFor(
        () => !processExists(child.pid), 5000,
        "an uncustodied launch to leave no surviving process");
      assert.equal(processExists(child.pid), false);
    } finally {
      try { process.kill(-child.pid, "SIGKILL"); } catch {}
      try { child.kill("SIGKILL"); } catch {}
    }
  });

test("a browser adopted after custody was released is still terminated",
  { skip: process.platform === "win32" }, async () => {
    const custody = createBrowserCustody();
    // Cleanup runs first and finds nothing, exactly as it does when a deadline
    // expires while a launch is still in flight.
    await custody.release();
    const child = await spawnDetachedStandIn();
    try {
      custody.adopt(child);
      // Released custody signals its late arrival synchronously, so the process
      // is already condemned before this line can await anything.
      await waitFor(
        () => !processExists(child.pid), 5000,
        "a late-adopted browser to leave no surviving process");
      assert.equal(processExists(child.pid), false);
    } finally {
      try { process.kill(-child.pid, "SIGKILL"); } catch {}
      try { child.kill("SIGKILL"); } catch {}
    }
  });

test("guardian custody waits as long as the launch it belongs to", () => {
  // A capture launches under its whole capture deadline; a guardian that is
  // merely slow to start on a loaded machine must not fail it sooner.
  assert.equal(guardianCustodyTimeoutMs(30000), 30000);
  assert.equal(guardianCustodyTimeoutMs(90000), 90000);
  // A launch with a shorter deadline keeps the floor that start-up needs.
  assert.equal(guardianCustodyTimeoutMs(2000), GUARDIAN_CUSTODY_MIN_TIMEOUT_MS);
  assert.equal(guardianCustodyTimeoutMs(undefined), GUARDIAN_CUSTODY_MIN_TIMEOUT_MS);
  assert.equal(guardianCustodyTimeoutMs(Number.NaN), GUARDIAN_CUSTODY_MIN_TIMEOUT_MS);
});

test("launch identity probe waits for a pid that is not yet the browser",
  { skip: process.platform === "win32" }, async () => {
    const root = await mkdtemp(
      path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-late-exec");
    const lateExec = path.join(root, "late-exec.sh");
    let child = null;
    try {
      // Before the exec the pid still carries this wrapper's argv, which owns
      // no profile — the window a single probe misreads as a violation.
      await writeFile(lateExec, `#!/bin/sh
sleep 0.6
exec /bin/sh -c 'while :; do sleep 1; done' pulp-fake-browser \\
  "--user-data-dir=$1" --disable-background-networking
`, "utf8");
      await chmod(lateExec, 0o700);
      await createEmptyProfile(profile);
      child = spawn("/bin/sh", [lateExec, profile],
        { detached: true, stdio: "ignore" });
      const identity = await resolveOwnedBrowserIdentity(child, profile, 10000);
      assert.match(identity, /pulp-fake-browser/);
      assert.ok(identity.includes(`--user-data-dir=${profile}`));
    } finally {
      if (child?.pid) {
        try { process.kill(-child.pid, "SIGKILL"); } catch {}
      }
      await rm(root, { recursive: true, force: true });
    }
  });

test("launch identity probe still fails closed on a foreign process",
  { skip: process.platform === "win32" }, async () => {
    const root = await mkdtemp(
      path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-foreign");
    let child = null;
    try {
      await createEmptyProfile(profile);
      child = spawn("/bin/sh", ["-c", "while :; do sleep 1; done"],
        { detached: true, stdio: "ignore" });
      await assert.rejects(
        resolveOwnedBrowserIdentity(child, profile, 400),
        /browser launch identity did not match its owned profile/);
    } finally {
      if (child?.pid) {
        try { process.kill(-child.pid, "SIGKILL"); } catch {}
      }
      await rm(root, { recursive: true, force: true });
    }
  });

test("launch identity probe abandons a child that already exited",
  { skip: process.platform === "win32" }, async () => {
    const root = await mkdtemp(
      path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-exited");
    try {
      await createEmptyProfile(profile);
      const child = spawn("/bin/sh", ["-c", "exit 0"], { stdio: "ignore" });
      await new Promise((resolve) => child.once("exit", resolve));
      const started = Date.now();
      await assert.rejects(
        resolveOwnedBrowserIdentity(child, profile, 15000),
        /browser exited before its launch identity could be verified/);
      assert.ok(Date.now() - started < 5000,
        "an exited child must not consume the probe budget");
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

test("an owner exits as soon as its browser teardown completes",
  { skip: process.platform === "win32", timeout: 30000 }, async () => {
    // Teardown bounds each wait (guardian exit, browser exit) with a timer. A
    // bound that stays armed after the wait it guards has finished keeps the
    // owner's event loop alive, so every capture process outlived its own
    // cleanup by seconds. Run a real launch and teardown in a separate owner
    // and time how long it takes to exit once teardown has returned.
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-prompt-exit");
    const fakeBrowser = path.join(root, "fake-browser.sh");
    const ownerScript = path.join(root, "owner.mjs");
    try {
      await writeFile(fakeBrowser, `#!/bin/sh
profile=""
for arg in "$@"; do
  case "$arg" in
    --user-data-dir=*) profile="\${arg#--user-data-dir=}" ;;
  esac
done
test -n "$profile" || exit 64
printf '{"id":1,"result":{}}\\000' >&4
while :; do sleep 1; done
`, "utf8");
      await chmod(fakeBrowser, 0o700);
      const moduleUrl = pathToFileURL(
        fileURLToPath(new URL("./browser_process.mjs", import.meta.url))).href;
      await writeFile(ownerScript, `
import { createEmptyProfile, launchBrowser, terminateBrowser } from ${JSON.stringify(moduleUrl)};
const [profile, browser] = process.argv.slice(2);
await createEmptyProfile(profile);
const launched = await launchBrowser(browser, profile, 5000);
await terminateBrowser(launched.child);
process.stdout.write("terminated\\n");
`, "utf8");
      const owner = spawn(process.execPath, [ownerScript, profile, fakeBrowser], {
        stdio: ["ignore", "pipe", "inherit"],
      });
      let terminatedAt = 0;
      owner.stdout.on("data", (chunk) => {
        if (String(chunk).includes("terminated")) terminatedAt = Date.now();
      });
      const exitCode = await new Promise((resolve) => owner.once("exit", resolve));
      const exitedAt = Date.now();
      assert.equal(exitCode, 0, "the owner must launch and tear down cleanly");
      assert.notEqual(terminatedAt, 0, "the owner never reported teardown");
      // Teardown itself has already waited for the guardian; what remains is
      // process exit, which takes milliseconds when no timer is left armed.
      assert.ok(exitedAt - terminatedAt < 2000,
        `owner lingered ${exitedAt - terminatedAt}ms after teardown returned`);
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

test("the CDP pipe frames NUL-terminated messages across chunk boundaries",
  async () => {
    const toBrowser = new PassThrough();
    const fromBrowser = new PassThrough();
    const pipe = new CdpPipe(toBrowser, fromBrowser);
    const received = [];
    pipe.onMessage((message) => received.push(JSON.parse(message)));
    const written = [];
    toBrowser.on("data", (chunk) => written.push(chunk));

    pipe.send(JSON.stringify({ id: 7, method: "Browser.getVersion" }));
    await new Promise((resolve) => setImmediate(resolve));
    assert.equal(Buffer.concat(written).toString("utf8"),
      '{"id":7,"method":"Browser.getVersion"}\0');

    // One message split inside a multi-byte character, then a chunk holding
    // the rest of it and a complete second message, as a large reply arrives.
    const bytes = Buffer.from(
      '{"id":1,"result":{"text":"\u00e9"}}\0{"method":"Page.loadEventFired",');
    const split = bytes.indexOf(0xc3) + 1;
    fromBrowser.write(bytes.subarray(0, split));
    fromBrowser.write(bytes.subarray(split));
    fromBrowser.write('"sessionId":"S"}\0');
    await new Promise((resolve) => setImmediate(resolve));
    assert.deepEqual(received, [
      { id: 1, result: { text: "\u00e9" } },
      { method: "Page.loadEventFired", sessionId: "S" },
    ]);

    let closed = false;
    pipe.onClose(() => { closed = true; });
    fromBrowser.end();
    await new Promise((resolve) => setImmediate(resolve));
    assert.equal(closed, true);
    assert.throws(() => pipe.send("{}"), /CDP pipe closed/);
  });

test("the browser is driven over a debugging pipe, not a TCP port",
  { skip: process.platform === "win32" }, async () => {
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-process-test-"));
    const profile = path.join(root, "pulp-browser-capture-pipe");
    const fakeBrowser = path.join(root, "fake-browser.sh");
    let launched;
    try {
      // Answer the launch's readiness request only on fd 4, so the launch
      // succeeds only if its CDP traffic really travels the pipe.
      await writeFile(fakeBrowser, `#!/bin/sh
profile=""
for arg in "$@"; do
  case "$arg" in
    --user-data-dir=*) profile="\${arg#--user-data-dir=}" ;;
  esac
done
test -n "$profile" || exit 64
for arg in "$@"; do printf '%s\\n' "$arg"; done > "$profile/browser.args"
request=$(dd bs=1 count=38 <&3 2>/dev/null)
test "$request" = '{"id":1,"method":"Browser.getVersion"}' || exit 65
printf '{"id":1,"result":{}}\\000' >&4
while :; do sleep 1; done
`, "utf8");
      await chmod(fakeBrowser, 0o700);
      await createEmptyProfile(profile);
      launched = await launchBrowser(fakeBrowser, profile, 5000);
      assert.ok(launched.pipe instanceof CdpPipe);
      assert.equal("endpoint" in launched, false);
      const args = (await readFile(
        path.join(profile, "browser.args"), "utf8")).trim().split("\n");
      assert.ok(args.includes("--remote-debugging-pipe"), args.join(" "));
      assert.deepEqual(
        args.filter((argument) =>
          argument.startsWith("--remote-debugging-port") ||
          argument.startsWith("--remote-debugging-address")),
        []);
    } finally {
      if (launched?.child) await terminateBrowser(launched.child);
      await rm(root, { recursive: true, force: true });
    }
  });

test("capture mutes both browser kinds and only the full browser needs the headless flag", () => {
  assert.deepEqual(headlessModeArguments(
    "/cache/151/mac-arm64-headless-shell/chrome-headless-shell-mac-arm64/chrome-headless-shell"), ["--mute-audio"]);
  assert.deepEqual(headlessModeArguments("/cft/chrome-headless-shell-win64/chrome-headless-shell.exe"), ["--mute-audio"]);
  assert.deepEqual(headlessModeArguments(
    "/cache/151/mac-arm64/chrome-mac-arm64/Google Chrome for Testing.app/Contents/MacOS/Google Chrome for Testing"),
    ["--headless=new", "--mute-audio"]);
  assert.deepEqual(headlessModeArguments("/usr/bin/chromium"), ["--headless=new", "--mute-audio"]);
});
