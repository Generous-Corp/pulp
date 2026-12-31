// SPDX-License-Identifier: MIT
import { createHash } from "node:crypto";
import { spawn } from "node:child_process";
import { closeSync } from "node:fs";
import {
  mkdir,
  mkdtemp,
  readFile,
  readdir,
  rm,
  writeFile,
} from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

import { browserEnvironment } from "./security.mjs";

function delay(milliseconds) {
  return new Promise((resolve) => setTimeout(resolve, milliseconds));
}

// Waits for `promise` or `milliseconds`, whichever comes first, and clears the
// timer either way. `Promise.race([promise, delay(ms)])` leaves the losing
// timer armed, and an armed timer keeps Node's event loop alive: a capture
// whose guardian exited promptly still sat out the rest of a six-second
// teardown bound before its process could exit.
export async function waitAtMost(promise, milliseconds) {
  let timer;
  try {
    await Promise.race([
      promise,
      new Promise((resolve) => { timer = setTimeout(resolve, milliseconds); }),
    ]);
  } finally {
    clearTimeout(timer);
  }
}

// How long a launch waits for its lifecycle guardian to publish custody. The
// guardian is a fresh Node process that must start, verify the browser's
// identity and write its readiness marker, so its start-up time scales with
// the machine's load: a fixed budget has been overrun at 1.5 and then at 5
// seconds, and a missed budget tears down a healthy launch. The wait already
// fails at once when the guardian exits, so a separate short timer protects
// nothing; custody therefore shares the launch's own deadline, the one the
// DevTools endpoint wait uses, and never waits less than this floor.
export const GUARDIAN_CUSTODY_MIN_TIMEOUT_MS = 5000;

export function guardianCustodyTimeoutMs(launchTimeoutMs) {
  return Number.isFinite(launchTimeoutMs)
    ? Math.max(GUARDIAN_CUSTODY_MIN_TIMEOUT_MS, launchTimeoutMs)
    : GUARDIAN_CUSTODY_MIN_TIMEOUT_MS;
}

const OWNER_MARKER = ".pulp-browser-owner-v1.json";
const GUARDIAN_READY = ".pulp-browser-guardian-ready";
const ANCHOR_FAILURE = ".pulp-browser-anchor-failure";
const RUNTIME_HOME = ".pulp-browser-runtime-home";
const guardians = new WeakMap();

async function browserRuntimeEnvironment(profileDir) {
  const environment = browserEnvironment();
  if (process.platform === "win32") return environment;

  // Do not forward the caller's HOME or XDG paths into Chromium or the
  // detached guardian. Some hosted Node installations still require a home
  // directory during process startup, while Chromium and Fontconfig use it for
  // mutable caches. Keep that state inside the already-owned disposable
  // profile instead of exposing the user's real home or falling back to `/`.
  const home = path.join(profileDir, RUNTIME_HOME);
  const cache = path.join(home, ".cache");
  const config = path.join(home, ".config");
  const data = path.join(home, ".local", "share");
  await Promise.all([
    mkdir(cache, { recursive: true }),
    mkdir(config, { recursive: true }),
    mkdir(data, { recursive: true }),
  ]);
  return {
    ...environment,
    HOME: home,
    XDG_CACHE_HOME: cache,
    XDG_CONFIG_HOME: config,
    XDG_DATA_HOME: data,
  };
}

function processExists(pid) {
  try {
    process.kill(pid, 0);
    return true;
  } catch (error) {
    return error?.code === "EPERM";
  }
}

function processGroupExists(processGroupId) {
  if (process.platform === "win32") return processExists(processGroupId);
  try {
    process.kill(-processGroupId, 0);
    return true;
  } catch (error) {
    return error?.code === "EPERM";
  }
}

async function commandOutput(command, args) {
  return await new Promise((resolve) => {
    let settled = false;
    let timer;
    const finish = (output) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      resolve(output);
    };
    const child = spawn(command, args, {
      env: browserEnvironment(),
      stdio: ["ignore", "pipe", "ignore"],
      windowsHide: true,
    });
    timer = setTimeout(() => {
      try { child.kill("SIGKILL"); } catch {}
      finish("");
    }, 3000);
    let output = "";
    child.stdout?.on("data", (chunk) => {
      if (output.length < 128 * 1024) output += String(chunk);
    });
    child.once("error", () => finish(""));
    child.once("exit", (code) => finish(code === 0 ? output.trim() : ""));
  });
}

export async function browserProcessIdentity(pid) {
  if (!Number.isInteger(pid) || pid <= 0 || !processExists(pid)) return "";
  if (process.platform === "win32") {
    const script =
      `$p=Get-CimInstance Win32_Process -Filter \"ProcessId=${pid}\";` +
      "if($p){$p.CreationDate.ToString('o')+' '+$p.CommandLine}";
    return await commandOutput(
      "powershell.exe", ["-NoProfile", "-NonInteractive", "-Command", script]);
  }
  return await commandOutput(
    "/bin/ps", ["-ww", "-p", String(pid), "-o", "lstart=", "-o", "command="]);
}

// Whether a process other than the group's leader is still in the group. A
// listing that cannot be read, or that may have been cut short at
// commandOutput's cap, answers yes, so the caller keeps waiting as if it could
// not tell.
async function processGroupHasMembersBesidesLeader(processGroupId) {
  const listing = await commandOutput("/bin/ps", ["-A", "-o", "pid=", "-o", "pgid="]);
  if (!listing || listing.length >= 120 * 1024) return true;
  let leader = false;
  for (const line of listing.split("\n")) {
    const [pid, pgid] = line.trim().split(/\s+/).map(Number);
    if (pgid !== processGroupId) continue;
    if (pid !== processGroupId) return true;
    leader = true;
  }
  return !leader;
}

function identityHash(identity) {
  return createHash("sha256").update(identity).digest("hex");
}

function identityOwnsProfile(identity, profileDir) {
  const argument = `--user-data-dir=${profileDir}`;
  const nextArgument = "--disable-background-networking";
  return identity.endsWith(argument) ||
    identity.endsWith(`"${argument}"`) ||
    identity.includes(`${argument} ${nextArgument}`) ||
    identity.includes(`"${argument}" ${nextArgument}`);
}

async function processIdentityMatches(pid, expectedIdentityHash, profileDir) {
  const identity = await browserProcessIdentity(pid);
  return Boolean(identity && identityHash(identity) === expectedIdentityHash &&
    identityOwnsProfile(identity, profileDir));
}

async function terminateOwnedBrowserPid(
  pid, expectedIdentityHash, profileDir) {
  if (!await processIdentityMatches(pid, expectedIdentityHash, profileDir)) {
    return false;
  }
  if (process.platform === "win32") {
    const treeKill = spawn(
      "taskkill.exe", ["/pid", String(pid), "/T", "/F"],
      { stdio: "ignore", windowsHide: true });
    await waitAtMost(new Promise((resolve) => {
      treeKill.once("error", resolve);
      treeKill.once("exit", resolve);
    }), 1500);
    return true;
  }
  try {
    // No await or separate existence probe may sit between the exact identity
    // recheck above and this signal: a numeric PID/PGID is not an identity.
    process.kill(-pid, "SIGTERM");
  } catch {
    return !processGroupExists(pid);
  }
  // The grace period is for Chromium and its helpers. The anchor that leads
  // the group ignores SIGTERM by design, so the group never empties on its
  // own; once the anchor is all that is left, nothing is waiting for grace.
  const deadline = Date.now() + 1500;
  while (Date.now() < deadline && processGroupExists(pid) &&
      await processGroupHasMembersBesidesLeader(pid)) {
    await delay(25);
  }
  if (!processGroupExists(pid)) return true;
  if (!await processIdentityMatches(pid, expectedIdentityHash, profileDir)) {
    return false;
  }
  try {
    process.kill(-pid, "SIGKILL");
  } catch {
    // The exact process group may have exited between the check and signal.
  }
  const killDeadline = Date.now() + 1000;
  while (Date.now() < killDeadline && processGroupExists(pid)) await delay(25);
  return !processGroupExists(pid);
}

// The only authorization available before the guardian records custody: with
// no ownership marker and no recorded identity hash to recheck yet, the
// unreaped handle is the one thing still naming this process. POSIX does not
// reuse a child's pid until its parent waits, and `exitCode === null` is
// exactly "not yet waited for", so at that check the number still names our
// child, running or zombie. Nothing may await between the check and the
// signal; the reap and the exitCode assignment land together.
//
// The negated pid is authorized by a narrower argument than it looks. The
// handle does not pin the GROUP — a group outlives its leader, and the zombie
// pins only the leader's pid. What holds is that a group's id is its leader's
// pid, so while the handle holds that number no OTHER group can come to bear
// it: kill(-pid) reaches this child's group or nothing, never a stranger's.
// Detached spawn makes the child that leader; before its setsid lands it leads
// no group at all, which is the ESRCH the catch below falls back from. Both
// halves are POSIX rather than Darwin behaviour, so they hold on Linux too.
// Windows has no group: there this reaches the direct child only, and tearing
// the browser's process tree down remains taskkill /T's job.
function signalOwnedChildGroup(child, signal) {
  if (!child || child.exitCode !== null) return false;
  if (process.platform === "win32") {
    try { child.kill(signal); } catch {}
    return true;
  }
  try {
    process.kill(-child.pid, signal);
  } catch {
    // A detached child whose setsid has not landed yet leads no group.
    try { child.kill(signal); } catch {}
  }
  return true;
}

// Terminate a child this process spawned and still holds, whatever the
// guardian did or did not record. Without it a capture torn down between spawn
// and custody returns having removed the profile while the launched group runs
// on under init.
async function terminateOwnedChildHandle(child) {
  if (!child || child.exitCode !== null) return;
  if (!processGroupExists(child.pid)) return;
  if (!signalOwnedChildGroup(child, "SIGTERM")) return;
  const deadline = Date.now() + 1500;
  while (Date.now() < deadline && child.exitCode === null &&
      processGroupExists(child.pid)) {
    await delay(25);
  }
  if (!processGroupExists(child.pid)) return;
  if (!signalOwnedChildGroup(child, "SIGKILL")) return;
  const killDeadline = Date.now() + 1000;
  while (Date.now() < killDeadline && child.exitCode === null &&
      processGroupExists(child.pid)) {
    await delay(25);
  }
}

async function writeOwnershipMarker(profileDir, browserPid, browserIdentity) {
  const ownerIdentity = await browserProcessIdentity(process.pid);
  if (!ownerIdentity || !browserIdentity) {
    throw new Error("could not establish browser lifecycle process identity");
  }
  const marker = {
    schema: "pulp-browser-owner-v1",
    owner_pid: process.pid,
    owner_identity_sha256: identityHash(ownerIdentity),
    browser_pid: browserPid,
    browser_identity_sha256: identityHash(browserIdentity),
  };
  await writeFile(
    path.join(profileDir, OWNER_MARKER), `${JSON.stringify(marker)}\n`,
    { encoding: "utf8", mode: 0o600 });
}

async function recoverStaleBrowserProfile(profileDir) {
  const markerPath = path.join(profileDir, OWNER_MARKER);
  let marker;
  try {
    marker = JSON.parse(await readFile(markerPath, "utf8"));
  } catch {
    return false;
  }
  if (marker?.schema !== "pulp-browser-owner-v1" ||
      !Number.isInteger(marker.owner_pid) ||
      !Number.isInteger(marker.browser_pid) ||
      typeof marker.owner_identity_sha256 !== "string" ||
      typeof marker.browser_identity_sha256 !== "string") {
    return false;
  }

  const ownerIdentity = await browserProcessIdentity(marker.owner_pid);
  if (ownerIdentity &&
      identityHash(ownerIdentity) === marker.owner_identity_sha256) {
    return false;
  }

  const browserIdentity = await browserProcessIdentity(marker.browser_pid);
  if (browserIdentity) {
    if (identityHash(browserIdentity) !== marker.browser_identity_sha256 ||
        !identityOwnsProfile(browserIdentity, profileDir)) {
      return false;
    }
    await terminateOwnedBrowserPid(
      marker.browser_pid, marker.browser_identity_sha256, profileDir);
    if (processGroupExists(marker.browser_pid)) return false;
  } else if (processGroupExists(marker.browser_pid)) {
    // The recorded leader is gone, so its process-start identity can no longer
    // be rechecked. Preserve a surviving group fail-closed: after a reboot or
    // PID reuse, its numeric PGID alone is not enough proof to signal it.
    return false;
  }
  await rm(profileDir, { force: true, recursive: true, maxRetries: 3 });
  return true;
}

export async function recoverStaleBrowserProfiles(parentDir) {
  let entries;
  try {
    entries = await readdir(parentDir, { withFileTypes: true });
  } catch {
    return 0;
  }
  let recovered = 0;
  for (const entry of entries
    .filter((candidate) => candidate.isDirectory() &&
      candidate.name.startsWith("pulp-browser-capture-"))) {
    if (await recoverStaleBrowserProfile(path.join(parentDir, entry.name))) {
      recovered++;
    }
  }
  return recovered;
}

// A just-spawned pid is not immediately identifiable. `/bin/ps` can exceed its
// own budget on a saturated host and report nothing, and between fork and exec
// the pid still carries this process's argv, which owns no profile. Both look
// identical to a real custody violation from a single probe, so probe until the
// pid identifies as the browser that owns this profile. Still fail closed: a
// pid that never proves ownership is never guarded.
const IDENTITY_PROBE_BUDGET_MS = 15000;
const IDENTITY_PROBE_MIN_INTERVAL_MS = 50;
const IDENTITY_PROBE_MAX_INTERVAL_MS = 500;

export async function resolveOwnedBrowserIdentity(
  child, profileDir, budgetMs = IDENTITY_PROBE_BUDGET_MS) {
  if (!child?.pid) throw new Error("browser launched without a process id");
  const deadline = Date.now() + budgetMs;
  let interval = IDENTITY_PROBE_MIN_INTERVAL_MS;
  let everReadable = false;
  for (;;) {
    const identity = await browserProcessIdentity(child.pid);
    if (identity) {
      everReadable = true;
      if (identityOwnsProfile(identity, profileDir)) return identity;
    }
    if (child.exitCode != null || child.signalCode != null) {
      throw new Error(
        "browser exited before its launch identity could be verified");
    }
    if (Date.now() >= deadline) break;
    await delay(interval);
    interval = Math.min(interval * 2, IDENTITY_PROBE_MAX_INTERVAL_MS);
  }
  throw new Error(everReadable
    ? "browser launch identity did not match its owned profile"
    : "browser launch identity could not be read before the probe deadline");
}

async function startBrowserGuardian(child, profileDir, launchTimeoutMs) {
  const browserIdentity = await resolveOwnedBrowserIdentity(child, profileDir);
  await writeOwnershipMarker(profileDir, child.pid, browserIdentity);
  const custody = {
    guardian: null,
    profileDir,
    expectedIdentityHash: identityHash(browserIdentity),
  };
  guardians.set(child, custody);

  const guardian = spawn(
    process.execPath,
    [fileURLToPath(import.meta.url), "guard", String(child.pid), profileDir,
      identityHash(browserIdentity)],
    {
      detached: true,
      env: await browserRuntimeEnvironment(profileDir),
      stdio: ["pipe", "ignore", "ignore"],
      windowsHide: true,
    });
  await new Promise((resolve, reject) => {
    guardian.once("spawn", resolve);
    guardian.once("error", reject);
  });
  custody.guardian = guardian;
  guardian.unref();
  guardian.stdin?.unref?.();
  const readyPath = path.join(profileDir, GUARDIAN_READY);
  const deadline = Date.now() + guardianCustodyTimeoutMs(launchTimeoutMs);
  while (Date.now() < deadline) {
    if (guardian.exitCode !== null) {
      throw new Error("browser lifecycle guardian exited before custody");
    }
    try {
      if ((await readFile(readyPath, "utf8")).trim() ===
          identityHash(browserIdentity)) return;
    } catch {
      // The guardian publishes readiness after its own identity check.
    }
    await delay(25);
  }
  throw new Error("browser lifecycle guardian did not establish custody");
}

async function stopBrowserGuardian(child) {
  const custody = guardians.get(child);
  guardians.delete(child);
  const guardian = custody?.guardian;
  if (!guardian) return custody ?? null;
  if (guardian.exitCode !== null) return custody;
  const exited = new Promise((resolve) => guardian.once("exit", resolve));
  guardian.stdin?.end();
  await waitAtMost(exited, 6000);
  return custody;
}

async function runGuardian(browserPid, profileDir, expectedIdentityHash) {
  const initialIdentity = await browserProcessIdentity(browserPid);
  if (!initialIdentity || identityHash(initialIdentity) !== expectedIdentityHash ||
      !identityOwnsProfile(initialIdentity, profileDir)) {
    process.exitCode = 2;
    return;
  }
  await writeFile(
    path.join(profileDir, GUARDIAN_READY), `${expectedIdentityHash}\n`,
    { encoding: "utf8", mode: 0o600 });
  await new Promise((resolve) => {
    process.stdin.once("end", resolve);
    process.stdin.once("error", resolve);
    process.stdin.resume();
  });
  const currentIdentity = await browserProcessIdentity(browserPid);
  if (!currentIdentity) {
    // A missing group leader has no reusable identity with which to authorize
    // a signal. The POSIX launch path keeps a custody anchor alive precisely so
    // normal cleanup never reaches this fail-closed branch.
    process.exitCode = 3;
    return;
  }
  if (identityHash(currentIdentity) !== expectedIdentityHash ||
      !identityOwnsProfile(currentIdentity, profileDir)) {
    process.exitCode = 3;
    return;
  }
  if (!await terminateOwnedBrowserPid(
    browserPid, expectedIdentityHash, profileDir)) {
    process.exitCode = 3;
  }
}

async function runBrowserAnchor(browserPath, browserArgs) {
  // The detached anchor is the process-group leader whose exact start identity
  // the guardian records. Chromium may exit before a renderer, but this anchor
  // deliberately remains alive until the owner or guardian signals the whole
  // group, so cleanup never authorizes a signal from a reusable PGID alone.
  // SIGTERM is the group's grace signal. Chromium and its helpers receive it,
  // while the anchor stays available for an identity recheck before any
  // SIGKILL escalation.
  process.on("SIGTERM", () => {});
  process.stderr.on("error", () => {});
  const profileArgument = browserArgs.find(
    (argument) => argument.startsWith("--user-data-dir="));
  const profileDir = profileArgument?.slice("--user-data-dir=".length) ?? "";
  const publishFailure = async (message) => {
    if (!profileDir) return;
    try {
      await writeFile(path.join(profileDir, ANCHOR_FAILURE), `${message}\n`, {
        encoding: "utf8",
        mode: 0o600,
      });
    } catch {}
  };
  // The owner's CDP pipe arrives on this anchor's fds 3 and 4 and is handed to
  // Chromium at the same numbers. The anchor then drops its own copies, so the
  // owner sees end-of-file when the browser exits instead of a pipe this idle
  // process keeps open.
  const browser = spawn(browserPath, browserArgs, {
    detached: false,
    env: process.env,
    stdio: ["ignore", "ignore", "pipe", 3, 4],
    windowsHide: true,
  });
  for (const fd of [3, 4]) {
    try { closeSync(fd); } catch {}
  }
  let forwardedBytes = 0;
  browser.stderr?.on("data", (chunk) => {
    if (forwardedBytes >= 256 * 1024 || process.stderr.destroyed) return;
    const remaining = 256 * 1024 - forwardedBytes;
    const output = chunk.subarray(0, remaining);
    forwardedBytes += output.length;
    try { process.stderr.write(output); } catch {}
  });
  browser.once("error", async (error) => {
    process.stderr.write(
      `browser child launch failed (${error?.code ?? "spawn-error"})\n`);
    await publishFailure(`spawn ${error?.code ?? "error"}`);
  });
  browser.once("exit", async (code, signal) => {
    process.stderr.write(
      `browser child exited (${signal ?? code ?? "unknown"})\n`);
    await publishFailure(`exit ${signal ?? code ?? "unknown"}`);
  });
  setInterval(() => {}, 60 * 60 * 1000);
}

// Chromium's --remote-debugging-pipe transport: the browser reads protocol
// messages from its fd 3 and writes them to its fd 4, each terminated by a NUL
// byte. Unlike --remote-debugging-port it listens on no socket, so no other
// local process can attach to the capture browser and drive it.
export class CdpPipe {
  constructor(writable, readable) {
    this.writable = writable;
    this.readable = readable;
    this.closed = false;
    this.partial = [];
    this.messageListeners = new Set();
    this.closeListeners = new Set();
    readable.on("data", (chunk) => this.receive(chunk));
    const finish = () => this.finish();
    readable.once("end", finish);
    readable.once("close", finish);
    readable.on("error", finish);
    writable.once("close", finish);
    writable.on("error", finish);
  }

  receive(chunk) {
    let start = 0;
    for (let end = chunk.indexOf(0); end !== -1; end = chunk.indexOf(0, start)) {
      this.partial.push(chunk.subarray(start, end));
      const message = Buffer.concat(this.partial).toString("utf8");
      this.partial = [];
      start = end + 1;
      for (const listener of [...this.messageListeners]) listener(message);
    }
    if (start < chunk.length) this.partial.push(chunk.subarray(start));
  }

  onMessage(listener) {
    this.messageListeners.add(listener);
    return () => this.messageListeners.delete(listener);
  }

  onClose(listener) {
    if (this.closed) queueMicrotask(listener);
    else this.closeListeners.add(listener);
  }

  send(message) {
    if (this.closed) throw new Error("CDP pipe closed");
    this.writable.write(`${message}\0`);
  }

  finish() {
    if (this.closed) return;
    this.closed = true;
    this.writable.destroy();
    this.readable.destroy();
    for (const listener of this.closeListeners) listener();
    this.closeListeners.clear();
    this.messageListeners.clear();
  }

  close() {
    this.finish();
  }
}

const pipes = new WeakMap();
const PIPE_READY_REQUEST_ID = 1;

// The pipe exists from spawn, so readiness is the browser answering on it.
// The request is written at once and the listener registered before any data
// can be read; Chromium reads it when its DevTools handler starts.
function requestPipeReadiness(pipe) {
  return new Promise((resolve, reject) => {
    const unsubscribe = pipe.onMessage((message) => {
      let parsed;
      try {
        parsed = JSON.parse(message);
      } catch {
        return;
      }
      if (parsed?.id !== PIPE_READY_REQUEST_ID) return;
      unsubscribe();
      if (parsed.error) {
        reject(new Error(`browser CDP readiness failed: ${parsed.error.message}`));
      } else {
        resolve();
      }
    });
    pipe.onClose(() => reject(new Error(
      "browser exited before CDP was ready (pipe closed)")));
    try {
      pipe.send(JSON.stringify({
        id: PIPE_READY_REQUEST_ID, method: "Browser.getVersion" }));
    } catch (error) {
      reject(error);
    }
  });
}

async function waitForPipeReady(ready, profileDir, child, timeoutMs) {
  let state = null;
  ready.then(() => { state = true; }, (error) => { state = error; });
  const deadline = Date.now() + timeoutMs;
  const anchorFailureFile = path.join(profileDir, ANCHOR_FAILURE);
  while (Date.now() < deadline) {
    if (child.exitCode !== null) {
      throw new Error(`browser exited before CDP was ready (${child.exitCode})`);
    }
    try {
      const failure = (await readFile(anchorFailureFile, "utf8")).trim();
      if (failure) {
        throw new Error(`browser exited before CDP was ready (${failure})`);
      }
    } catch (error) {
      if (error?.code !== "ENOENT") throw error;
    }
    if (state === true) return;
    if (state) throw state;
    await delay(50);
  }
  throw new Error("timed out waiting for browser CDP pipe");
}

export async function terminateBrowser(child) {
  if (!child) return;
  pipes.get(child)?.close();
  pipes.delete(child);
  if (child.exitCode !== null) {
    // Once the leader has exited its numeric PID is no longer an identity.
    // The guardian established custody while that identity was live, so only
    // it may terminate a surviving renderer process group.
    await stopBrowserGuardian(child);
    return;
  }
  const exited = new Promise((resolve) => child.once("exit", resolve));
  if (process.platform === "win32") {
    // Node's child.kill() maps to TerminateProcess on Windows and reaches only
    // the browser parent. taskkill /T closes Chromium's renderer/GPU process
    // tree as well, so the profile can be removed before the launcher exits.
    const treeKill = spawn(
      "taskkill.exe",
      ["/pid", String(child.pid), "/T", "/F"],
      { stdio: "ignore", windowsHide: true });
    const treeKillFinished = new Promise((resolve) => {
      treeKill.once("error", resolve);
      treeKill.once("exit", resolve);
    });
    await waitAtMost(treeKillFinished, 1500);
    if (treeKill.exitCode === null) {
      try {
        treeKill.kill("SIGKILL");
      } catch {
        // The taskkill helper may have exited between the check and signal.
      }
    }
    if (child.exitCode === null) {
      try {
        child.kill("SIGKILL");
      } catch {
        // taskkill may have reaped the browser between the state check and kill.
      }
    }
    await waitAtMost(exited, 1000);
    await stopBrowserGuardian(child);
    return;
  }
  // The guardian is the POSIX signal authority: closing its control pipe makes
  // it re-verify the stable custody anchor before signalling the group. If the
  // guardian itself failed after custody was recorded, one final local
  // identity check provides the same fail-closed cleanup boundary.
  const custody = await stopBrowserGuardian(child);
  if (processGroupExists(child.pid) && custody) {
    await terminateOwnedBrowserPid(
      child.pid, custody.expectedIdentityHash, custody.profileDir);
  }
  // Custody is absent for a launch torn down before the guardian recorded one,
  // and the guardian can fail after recording one. Either way the live handle
  // is still an identity, so neither case may return with the group running.
  await terminateOwnedChildHandle(child);
  await waitAtMost(exited, 1000);
}

// A capture's cleanup terminates whatever browser it has been handed, but a
// launch already in flight can hand one over afterwards, and the deadline path
// exits the runtime as soon as cleanup returns. Custody makes the handover
// total: releasing closes the slot before it awaits anything, so a child that
// arrives later is signalled by its adopter, synchronously, leaving no await
// for the runtime to exit through.
export function createBrowserCustody() {
  let adopted = null;
  let released = false;
  return {
    adopt(child) {
      adopted = child;
      if (released) signalOwnedChildGroup(child, "SIGKILL");
    },
    get child() {
      return adopted;
    },
    // Ends the adopted browser so that a fresh one can take its place. A
    // release that comes meanwhile still ends whichever is adopted then.
    async discard() {
      await terminateBrowser(adopted);
    },
    async release() {
      released = true;
      await terminateBrowser(adopted);
    },
  };
}

export async function createEmptyProfile(profileArg) {
  await recoverStaleBrowserProfiles(
    profileArg ? path.dirname(profileArg) : os.tmpdir());
  const profileDir = profileArg ||
    await mkdtemp(path.join(os.tmpdir(), "pulp-browser-capture-"));
  await mkdir(profileDir, { recursive: true });
  const entries = await readdir(profileDir);
  if (entries.length !== 0) {
    throw new Error("refusing to use a non-empty browser profile directory");
  }
  return profileDir;
}

// chrome-headless-shell is headless by construction; only the full browser
// needs the headless-mode flag. Both suppress speaker output during capture.
export function headlessModeArguments(browserPath) {
  const name = path.basename(String(browserPath ?? ""));
  return name === "chrome-headless-shell" || name === "chrome-headless-shell.exe"
    ? ["--mute-audio"] : ["--headless=new", "--mute-audio"];
}

export async function launchBrowser(
  browserPath, profileDir, timeoutMs, onSpawn = () => {},
  extraArgs = []) {
  const args = [
    ...headlessModeArguments(browserPath),
    "--remote-debugging-pipe",
    `--user-data-dir=${profileDir}`,
    "--disable-background-networking",
    "--disable-background-timer-throttling",
    "--disable-breakpad",
    "--disable-component-extensions-with-background-pages",
    "--disable-component-update",
    "--disable-default-apps",
    "--disable-domain-reliability",
    "--disable-extensions",
    // MacAppCodeSignClone: branded macOS Chrome copies its whole app bundle
    // into the per-user temp dir at launch and deletes it only on an orderly
    // exit, so every capture torn down by signal left ~1.4 GB behind. Chrome
    // takes one --disable-features value; keep every disabled feature here.
    "--disable-features=AutofillServerCommunication,MacAppCodeSignClone,MediaRouter,OptimizationHints,Translate",
    // Software composition avoids partially assembled full-page headless
    // tiles without forcing imported WebGL/Three.js into SwiftShader.
    "--disable-gpu-compositing",
    "--disable-renderer-backgrounding",
    "--disable-sync",
    "--enable-automation",
    "--force-color-profile=srgb",
    "--hide-scrollbars",
    "--lang=en-US",
    "--metrics-recording-only",
    "--no-default-browser-check",
    "--no-first-run",
    "--password-store=basic",
    "--use-mock-keychain",
    ...extraArgs,
    "about:blank",
  ];
  const environment = await browserRuntimeEnvironment(profileDir);
  const executable = process.platform === "win32" ? browserPath : process.execPath;
  const launchArgs = process.platform === "win32" ? args : [
    fileURLToPath(import.meta.url), "anchor", browserPath, ...args,
  ];
  // fds 3 and 4 carry CDP (see CdpPipe). On POSIX they reach Chromium through
  // the anchor; on Windows libuv hands them to the browser as CRT handles 3 and
  // 4, which is what Chromium's pipe handler reads there.
  const child = spawn(executable, launchArgs, {
    detached: process.platform !== "win32",
    env: environment,
    stdio: ["ignore", "ignore", "pipe", "pipe", "pipe"],
    windowsHide: true,
  });
  const pipe = new CdpPipe(child.stdio[3], child.stdio[4]);
  pipes.set(child, pipe);
  const ready = requestPipeReadiness(pipe);
  ready.catch(() => {});
  onSpawn(child);
  let stderr = "";
  child.stderr.on("data", (chunk) => {
    if (stderr.length < 256 * 1024) stderr += String(chunk);
  });
  child.once("error", (error) => {
    // Node's spawn error string embeds the complete executable path. Preserve
    // the actionable error code without persisting host-private paths.
    stderr += `\nbrowser launch failed (${error?.code ?? "spawn-error"})`;
  });
  try {
    await startBrowserGuardian(child, profileDir, timeoutMs);
    await waitForPipeReady(ready, profileDir, child, timeoutMs);
    return { child, pipe, stderr: () => stderr };
  } catch (error) {
    await terminateBrowser(child);
    error.message += stderr ? `: ${stderr.trim().slice(0, 1000)}` : "";
    throw error;
  }
}

if (process.argv[1] &&
    import.meta.url === pathToFileURL(path.resolve(process.argv[1])).href) {
  if (process.argv[2] === "guard") {
    const browserPid = Number(process.argv[3]);
    const profileDir = process.argv[4] ?? "";
    const expectedIdentityHash = process.argv[5] ?? "";
    if (!Number.isInteger(browserPid) || browserPid <= 0 || !profileDir ||
        !/^[0-9a-f]{64}$/.test(expectedIdentityHash)) {
      process.exitCode = 64;
    } else {
      await runGuardian(browserPid, profileDir, expectedIdentityHash);
    }
  } else if (process.argv[2] === "anchor") {
    const browserPath = process.argv[3] ?? "";
    const browserArgs = process.argv.slice(4);
    if (!browserPath || !browserArgs.some(
      (argument) => argument.startsWith("--user-data-dir="))) {
      process.exitCode = 64;
    } else {
      await runBrowserAnchor(browserPath, browserArgs);
    }
  }
}

// The pipe is the browser-level CDP session, so the page is found and
// attached to through Target.* rather than the HTTP /json listing a debugging
// port serves. `call` sends a browser-session command.
export async function pageTarget(call, timeoutMs) {
  const deadline = Date.now() + timeoutMs;
  let lastError = "";
  while (Date.now() < deadline) {
    try {
      const { targetInfos = [] } = await call("Target.getTargets");
      const page = targetInfos.find((target) => target.type === "page");
      if (page?.targetId) return page;
    } catch (error) {
      lastError = String(error);
    }
    await delay(50);
  }
  throw new Error(`browser exposed no page target: ${lastError}`);
}
