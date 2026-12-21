// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFile, spawn } from "node:child_process";
import {
  chmod,
  mkdir,
  mkdtemp,
  rm,
  stat,
  symlink,
  writeFile,
} from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";
import test from "node:test";

import {
  authorizeInput,
  browserEnvironment,
  hostResolverRules,
  installNetworkGuard,
  isPublicAddress,
  maskSecretText,
  normalizeSvgTemplateAttributes,
  prepareAuthorizedHtml,
  normalizeDeclaredHttpsOrigins,
  sanitizeCaptureError,
  sanitizeSnapshot,
  serveAuthorizedRoot,
  serveDenyProxy,
} from "./security.mjs";

test("normalizes only unresolved SVG numeric template attributes", () => {
  const source = '<line y1="{{c.sy}}" x2="{{c.end}}" stroke="{{c.col}}" />';
  const normalized = normalizeSvgTemplateAttributes(source);
  assert.match(normalized, /data-pulp-template-y1="\{\{c\.sy\}\}" y1="0"/);
  assert.match(normalized, /data-pulp-template-x2="\{\{c\.end\}\}" x2="0"/);
  assert.match(normalized, /stroke="\{\{c\.col\}\}"/);
});

test("preserves ordinary static SVG attributes byte-for-byte", () => {
  const source = '<line x1="0" y1="1" x2="2" y2="3" />';
  assert.equal(normalizeSvgTemplateAttributes(source), source);
});

test("prepares dynamic SVG HTML with reversible runtime restoration", () => {
  const prepared = prepareAuthorizedHtml('<html><head></head><body><line y1="{{c.sy}}"></body></html>');
  assert.match(prepared, /data-pulp-template-y1="\{\{c\.sy\}\}" y1="0"/);
  assert.match(prepared, /data-vellum-svg-template-restore/);
  assert.match(prepared, /removeAttribute\(attribute\)/);
});

const execFileAsync = promisify(execFile);
const captureScript = fileURLToPath(
  new URL("./capture.mjs", import.meta.url));
const securityModuleUrl = new URL("./security.mjs", import.meta.url).href;

async function withTempTree(label, body) {
  const root = await mkdtemp(
    path.join(os.tmpdir(), `pulp-browser-${label}-`));
  try {
    return await body(root);
  } finally {
    await rm(root, { force: true, recursive: true });
  }
}

test("authorized loopback server resolves sibling assets but no escapes",
  async () => withTempTree("server", async (tree) => {
    const staged = path.join(tree, "authorized root");
    const outside = path.join(tree, "outside.txt");
    await mkdir(path.join(staged, "assets"), { recursive: true });
    await writeFile(path.join(staged, "index.html"),
      '<html><head></head><body><line y1="{{c.sy}}"></body></html>');
    await writeFile(path.join(staged, "assets", "support.js"), "support();");
    await writeFile(outside, "secret");
    if (process.platform !== "win32") {
      await symlink(outside, path.join(staged, "assets", "escape.txt"));
    }

    const authorization = await authorizeInput(
      staged, path.join(staged, "index.html"));
    const served = await serveAuthorizedRoot(
      authorization.root, authorization.relativeEntry);
    try {
      const entry = await fetch(served.entryUrl);
      assert.equal(entry.status, 200);
      const entryText = await entry.text();
      assert.match(entryText, /data-pulp-template-y1="\{\{c\.sy\}\}" y1="0"/);
      assert.match(entryText, /data-vellum-svg-template-restore/);

      const sibling = await fetch(`${served.privatePrefix}assets/support.js`);
      assert.equal(sibling.status, 200);
      assert.equal(await sibling.text(), "support();");

      const favicon = await fetch(
        new URL("/favicon.ico", served.entryUrl));
      assert.equal(favicon.status, 204);

      const traversal = await fetch(
        `${served.privatePrefix}%2e%2e%2foutside.txt`);
      assert.equal(traversal.status, 404);

      if (process.platform !== "win32") {
        const symlinkEscape = await fetch(
          `${served.privatePrefix}assets/escape.txt`);
        assert.equal(symlinkEscape.status, 404);
      }
    } finally {
      await served.close();
    }
  }));

test("authorized loopback server serves an extensionless entry as HTML",
  async () => withTempTree("extensionless", async (tree) => {
    const entry = path.join(tree, "export");
    await writeFile(entry, "<!doctype html><main>Design</main>");
    const authorization = await authorizeInput(tree, entry);
    const served = await serveAuthorizedRoot(
      authorization.root, authorization.relativeEntry);
    try {
      const response = await fetch(served.entryUrl);
      assert.equal(
        response.headers.get("content-type"),
        "text/html; charset=utf-8");
    } finally {
      await served.close();
    }
  }));

test("authorized server implementation never reflects exception details", async () => {
  const source = await import("node:fs/promises").then(({ readFile }) =>
    readFile(fileURLToPath(new URL("./security.mjs", import.meta.url)), "utf8"));
  assert.doesNotMatch(source, /response\.end\(String\(error\)\)/);
  assert.match(source, /browser capture resource unavailable/);
});

test("authorized server assigns script MIME to extensionless dependencies",
  async () => withTempTree("extensionless-script", async (tree) => {
    const entry = path.join(tree, "index.html");
    const dependency = path.join(tree, "bootstrap");
    await writeFile(entry, '<script type="module" src="./bootstrap"></script>');
    await writeFile(dependency, "globalThis.ready = true;");
    const authorization = await authorizeInput(tree, entry);
    const served = await serveAuthorizedRoot(
      authorization.root, authorization.relativeEntry);
    try {
      const response = await fetch(`${served.privatePrefix}bootstrap`, {
        headers: { "Sec-Fetch-Dest": "script" },
      });
      assert.equal(
        response.headers.get("content-type"),
        "text/javascript; charset=utf-8");
    } finally {
      await served.close();
    }
  }));

test("default-network deny proxy refuses ordinary requests",
  async () => {
    const proxy = await serveDenyProxy();
    try {
      const response = await fetch(proxy.url);
      assert.equal(response.status, 403);
    } finally {
      await proxy.close();
    }
  });

test("loopback servers survive parallel client socket resets",
  async () => withTempTree("socket-reset", async (tree) => {
    await writeFile(path.join(tree, "index.html"), "<main>Design</main>");
    const script = `
      import { connect } from "node:net";
      import {
        serveAuthorizedRoot,
        serveDenyProxy,
      } from ${JSON.stringify(securityModuleUrl)};

      const root = ${JSON.stringify(tree)};
      const authorized = await serveAuthorizedRoot(root, "index.html");
      const proxy = await serveDenyProxy();
      const reset = (port, request) => new Promise((resolve) => {
        const socket = connect(port, "127.0.0.1", () => {
          socket.write(request);
          socket.resetAndDestroy();
          resolve();
        });
        socket.on("error", resolve);
      });
      try {
        const authorizedPort = Number(new URL(authorized.origin).port);
        const proxyPort = Number(new URL(proxy.url).port);
        await Promise.all(Array.from({ length: 100 }, (_, index) =>
          index % 2 === 0
            ? reset(
                proxyPort,
                "CONNECT example.com:443 HTTP/1.1\\\\r\\\\n" +
                  "Host: example.com\\\\r\\\\n\\\\r\\\\n")
            : reset(
                authorizedPort,
                "GET /truncated HTTP/1.1\\\\r\\\\n" +
                  "Host: 127.0.0.1\\\\r\\\\n")));
        await new Promise((resolve) => setTimeout(resolve, 100));
      } finally {
        await Promise.all([proxy.close(), authorized.close()]);
      }
    `;
    const { stderr } = await execFileAsync(
      process.execPath,
      ["--input-type=module", "--eval", script],
      { timeout: 10000 });
    assert.equal(stderr, "");
  }));

test("input authorization resolves symlinks before containment", {
  skip: process.platform === "win32",
},
  async () => withTempTree("authorize", async (tree) => {
    const staged = path.join(tree, "staged");
    const outside = path.join(tree, "outside.html");
    await mkdir(staged);
    await writeFile(outside, "<main>outside</main>");
    await symlink(outside, path.join(staged, "linked.html"));
    await assert.rejects(
      authorizeInput(staged, path.join(staged, "linked.html")),
      /escapes the authorized staged root/);
  }));

test("capture snapshots redact the private loopback token", () => {
  const prefix = "http://127.0.0.1:43123/private-token/";
  const snapshot = {
    strings: [
      `${prefix}index.html`,
      `url("${prefix}assets/skin.png")`,
    ],
    nested: { source: `${prefix}support.js` },
  };
  assert.deepEqual(sanitizeSnapshot(snapshot, prefix), {
    strings: [
      "pulp-capture:///index.html",
      'url("pulp-capture:///assets/skin.png")',
    ],
    nested: { source: "pulp-capture:///support.js" },
  });
});

test("redaction carries the authored frame through unchanged", () => {
  // The capture is deliberately larger than the design, so `authored_frame` is
  // the only thing that says where the design sits inside the image. A consumer
  // that loses it has to GUESS the offset, and a centred guess is wrong because
  // the growth is asymmetric — which is how a visually-close panel once scored
  // as 73% different. Redaction runs over the whole envelope, so this asserts
  // the geometry survives it: four numbers carry no path and no URL, and a null
  // frame must stay null rather than collapsing to a zero offset.
  const snapshot = {
    reference: {
      path: "browser.png",
      device_scale_factor: 2,
      authored_frame: { x: 120, y: 120, width: 760, height: 886.0625 },
    },
    unresolved: { authored_frame: null },
  };
  assert.deepEqual(sanitizeSnapshot(snapshot, ""), snapshot);
});

test("path redaction keeps the CSS alpha separator intact", () => {
  const snapshot = {
    strings: [
      "oklab(0.876866 -0.205044 0.134253 / 0.34)",
      "oklab(0.53 -0.07 0.045 / 0.26) 0px 1px 0px 0px inset",
      "linear-gradient(135deg, oklab(0.2 -0.005 0.003 / 0.9), rgb(10, 10, 10))",
      "rgb(184 248 192 / 62%)",
    ],
  };
  assert.deepEqual(sanitizeSnapshot(snapshot, "").strings, snapshot.strings);
});

test("path redaction leaves panel text that starts with a slash alone", () => {
  // Note-division labels are ordinary panel copy: every arpeggiator, delay and
  // LFO writes "/16". Redacting them replaced the user's own text with
  // "<local-path>", which no validator can see because the panel still renders
  // and the string is still a string.
  //
  // A leading slash does not name a file. A path has segments, so requiring a
  // second one separates "/16" from "/Users/someone/panel.html" without asking
  // the sanitizer to know which field it is looking at.
  const snapshot = {
    strings: [
      "/16",
      "/8",
      "1/16",
      "OF 16",
      "SYNC /4",
      "rate: /32 dotted",
    ],
  };
  assert.deepEqual(sanitizeSnapshot(snapshot, "").strings, snapshot.strings);
});

test("path redaction still removes real local paths", () => {
  const snapshot = {
    strings: [
      "failed at /Users/someone/Code/panel.html",
      "spawn /opt/homebrew/bin/node ENOENT",
      "C:\\Users\\someone\\panel.html",
    ],
  };
  const sanitized = sanitizeSnapshot(snapshot, "").strings;
  for (const value of sanitized) {
    assert.ok(
      !/Users|homebrew/u.test(value),
      `expected the local path to be redacted, got ${value}`);
    assert.match(value, /<local-path>/u);
  }
});

test("capture errors redact tokenized URLs from messages and health", () => {
  const prefix = "http://127.0.0.1:43123/private-token/";
  const error = new Error(
    `exception at ${prefix}editor.html:22`);
  error.health = {
    runtime_exceptions: [`at ${prefix}bundle.js:10`],
  };
  assert.deepEqual(sanitizeCaptureError(error, prefix), {
    message: "exception at pulp-capture:///editor.html:22",
    health: {
      runtime_exceptions: ["at pulp-capture:///bundle.js:10"],
    },
  });
});

test("capture errors redact host paths and external URL details", () => {
  const error = new Error(
    "spawn /Applications/Private Browser.app/Contents/MacOS/Private Browser " +
    "ENOENT at " +
    "https://example.com/private?q=secret");
  assert.deepEqual(sanitizeCaptureError(error, ""), {
    message: "spawn <local-path> ENOENT at https://example.com",
  });

  const linuxError = new Error(
    "realpath '/opt/acme secret/private.html' failed; " +
    "workspace=/workspace/acme/private.html");
  assert.deepEqual(sanitizeCaptureError(linuxError, ""), {
    message:
      "realpath '<local-path>' failed; workspace=<local-path>",
  });
});

test("browser environment forwards only the capture allowlist", () => {
  const environment = browserEnvironment({
    HOME: "/private/home",
    HTTPS_PROXY: "https://secret-proxy",
    LANG: "en_US.UTF-8",
    PATH: "/usr/bin",
    PULP_TOKEN: "secret",
    TMPDIR: "/tmp/capture",
  });
  assert.deepEqual(environment, {
    LANG: "en_US.UTF-8",
    PATH: "/usr/bin",
    TMPDIR: "/tmp/capture",
  });
});

test("network guard allows only exact reviewed HTTPS origins",
  async () => {
    const listeners = new Map();
    const calls = [];
    const cdp = {
      on(method, listener) {
        listeners.set(method, listener);
      },
      async call(method, params) {
        calls.push({ method, params });
      },
    };
    const guard = installNetworkGuard(
      cdp,
      "http://127.0.0.1:1234",
      ["https://cdn.example.com"],
      "http://127.0.0.1:1234/token/");
    await guard.enable();
    assert.deepEqual(calls.shift(), {
      method: "Network.setBlockedURLs",
      params: { urls: ["ws://*", "wss://*"] },
    });
    assert.deepEqual(calls.shift(), {
      method: "Fetch.enable",
      params: { patterns: [{ urlPattern: "*" }] },
    });

    await listeners.get("Fetch.requestPaused")({
      requestId: "local",
      request: { url: "http://127.0.0.1:1234/token/index.html" },
    });
    await listeners.get("Fetch.requestPaused")({
      requestId: "root-relative",
      request: { url: "http://127.0.0.1:1234/assets/app.js?v=1" },
    });
    await listeners.get("Fetch.requestPaused")({
      requestId: "allowed",
      request: { url: "https://cdn.example.com/icons.js?v=1" },
    });
    await listeners.get("Fetch.requestPaused")({
      requestId: "external",
      request: { url: "https://example.com/private?q=secret" },
    });
    listeners.get("Network.webSocketCreated")({
      url: "wss://socket.example.com/private?token=secret",
    });
    assert.equal(calls[0].method, "Fetch.continueRequest");
    assert.deepEqual(calls[1], {
      method: "Fetch.continueRequest",
      params: {
        requestId: "root-relative",
        url: "http://127.0.0.1:1234/token/assets/app.js?v=1",
      },
    });
    assert.equal(calls[2].method, "Fetch.continueRequest");
    assert.equal(calls[3].method, "Fetch.failRequest");
    assert.deepEqual(guard.blocked, [
      {
        url: "https://example.com",
        reason: "blockedByClient",
      },
      {
        url: "wss://socket.example.com",
        reason: "blockedByClient",
      },
    ]);
  });

test("declared origin policy rejects private and non-HTTPS endpoints", () => {
  assert.deepEqual(normalizeDeclaredHttpsOrigins([
    "https://cdn.example.com/a.js?token=secret",
    "https://CDN.example.com:443/other.js",
    "http://cdn.example.com/insecure.js",
    "wss://cdn.example.com/socket",
    "https://127.0.0.1/private",
    "https://169.254.169.254/latest/meta-data",
    "https://[::1]/private",
    "https://user:password@cdn.example.com/secret",
  ]), ["https://cdn.example.com"]);

  for (const address of [
    "127.0.0.1",
    "10.0.0.1",
    "100.64.0.1",
    "169.254.169.254",
    "172.16.0.1",
    "192.168.0.1",
    "198.51.100.1",
    "203.0.113.1",
    "::1",
    "::ffff:127.0.0.1",
    "64:ff9b::7f00:1",
    "100::1",
    "2001:db8::1",
    "2002:7f00:1::",
    "fd00::1",
    "fe80::1",
  ]) {
    assert.equal(isPublicAddress(address), false, address);
  }
  assert.equal(isPublicAddress("1.1.1.1"), true);
  assert.equal(isPublicAddress("2606:4700:4700::1111"), true);
});

test("host resolver rules pin reviewed hosts and deny every other lookup", () => {
  const resolved = new Map([
    ["https://cdn.example.com", {
      hostname: "cdn.example.com",
      address: "203.1.2.3",
    }],
  ]);
  assert.equal(
    hostResolverRules(resolved),
    "MAP cdn.example.com 203.1.2.3, MAP * ~NOTFOUND, EXCLUDE 127.0.0.1");
});

test("allowed external responses record content-addressed provenance",
  async () => {
    const listeners = new Map();
    const cdp = {
      on(method, listener) {
        listeners.set(method, listener);
      },
      async call(method) {
        if (method === "Network.getResponseBody") {
          return {
            body: Buffer.from("reviewed dependency").toString("base64"),
            base64Encoded: true,
          };
        }
      },
    };
    const guard = installNetworkGuard(
      cdp,
      "http://127.0.0.1:1234",
      ["https://cdn.example.com"]);
    listeners.get("Network.responseReceived")({
      requestId: "dependency",
      response: {
        url: "https://cdn.example.com/icons.js?cache=ignored",
        status: 200,
        mimeType: "text/javascript",
      },
    });
    listeners.get("Network.loadingFinished")({ requestId: "dependency" });
    await guard.awaitProvenance();
    assert.deepEqual(guard.external, [{
      url: "https://cdn.example.com",
      origin: "https://cdn.example.com",
      status: 200,
      mime_type: "text/javascript",
      sha256:
        "708298514230905ddc2a9bbb833a7950a18b46b5191280effff2206421e90c6b",
      size_bytes: 19,
    }]);
  });

test("capture fails closed when an allowed response cannot be hashed",
  async () => {
    const listeners = new Map();
    const cdp = {
      on(method, listener) {
        listeners.set(method, listener);
      },
      async call(method) {
        if (method === "Network.getResponseBody")
          throw new Error("body evicted");
      },
    };
    const guard = installNetworkGuard(
      cdp,
      "http://127.0.0.1:1234",
      ["https://cdn.example.com"]);
    listeners.get("Network.responseReceived")({
      requestId: "dependency",
      response: {
        url: "https://cdn.example.com/icons.js?secret=redacted",
        status: 200,
        mimeType: "text/javascript",
      },
    });
    listeners.get("Network.loadingFinished")({ requestId: "dependency" });
    await assert.rejects(
      guard.awaitProvenance(),
      (error) =>
        error.code === "capture-network-provenance-incomplete" &&
        !error.message.includes("secret="));
    assert.deepEqual(guard.external, []);
  });

test("failed browser launch still removes the ephemeral profile", {
  skip: Number(process.versions.node.split(".")[0]) < 22,
}, async () => withTempTree("cleanup", async (tree) => {
  const profile = path.join(tree, "profile");
  await mkdir(profile);
  await assert.rejects(
    execFileAsync(process.execPath, [
      captureScript,
      "probe",
      "--browser", path.join(tree, "definitely-not-a-browser"),
      "--profile-dir", profile,
      // Keep this deadline bounded but comfortably above loaded CI scheduling
      // latency. The assertion is about failed-launch cleanup, not whether an
      // ENOENT callback beats an unrelated 500 ms global deadline.
      "--timeout-ms", "5000",
    ]),
    /browser-capture-failed|browser exited before CDP was ready/);
  await assert.rejects(stat(profile), /ENOENT/);
}));

// A browser launched for a capture names that capture's directory in its own
// argv, so the process table can be asked directly whether cleanup reached the
// process rather than only the profile it was using. Commands are read, never
// pids: a pid is not an identity, and this only ever reports what it saw.
async function processCommandsMentioning(marker) {
  const { stdout } = await execFileAsync(
    "/bin/ps", ["-Aww", "-o", "pid=,command="]);
  return stdout.split("\n")
    .map((line) => line.trim().match(/^(\d+)\s+(.*)$/))
    .filter((match) => match && match[2].includes(marker))
    .map((match) => ({ pid: Number(match[1]), command: match[2] }));
}

// A test that finds a survivor has found a process nothing else will ever
// reap, on a machine other runs share. Take the pid from the same sample that
// proves the command still names this run's unique directory and signal it
// there; a pid read earlier names whatever inherited it since.
async function reapProcessesMentioning(marker) {
  for (const found of await processCommandsMentioning(marker)) {
    try { process.kill(-found.pid, "SIGKILL"); } catch {}
    try { process.kill(found.pid, "SIGKILL"); } catch {}
  }
}

// A guardian that escalates SIGTERM to SIGKILL is entitled to a grace period,
// so a process seen the instant the owner exits is not yet a leak. Wait for
// the table to settle and report what is left when it stops changing.
async function settledProcessesMentioning(marker, timeoutMs) {
  const deadline = Date.now() + timeoutMs;
  let seen = await processCommandsMentioning(marker);
  while (seen.length > 0 && Date.now() < deadline) {
    await new Promise((resolve) => setTimeout(resolve, 100));
    seen = await processCommandsMentioning(marker);
  }
  return seen;
}

test("capture deadline terminates the browser it launched", {
  skip: process.platform === "win32" ||
    Number(process.versions.node.split(".")[0]) < 22,
}, async () => withTempTree("deadline-cleanup", async (tree) => {
  const profile = path.join(tree, "profile");
  const browser = path.join(tree, "hanging-browser");
  await mkdir(profile);
  await writeFile(browser, `#!/bin/sh
while :; do sleep 1; done
`);
  await chmod(browser, 0o755);

  await assert.rejects(
    execFileAsync(process.execPath, [
      captureScript,
      "probe",
      "--browser", browser,
      "--profile-dir", profile,
      "--timeout-ms", "300",
    ]),
    (error) => {
      assert.equal(error.code, 124);
      assert.match(error.stderr, /browser-capture-timeout/);
      return true;
    });

  await assert.rejects(stat(profile), /ENOENT/);

  // The deadline above expires long after the launch has settled. The window
  // this guards is the one before the guardian has recorded custody of the
  // browser, which only a deadline that expires during the launch itself can
  // reach, and which a single attempt reaches only sometimes.
  for (let attempt = 0; attempt < 3; attempt += 1) {
    const racedProfile = path.join(tree, `race-${attempt}`);
    await mkdir(racedProfile);
    await assert.rejects(
      execFileAsync(process.execPath, [
        captureScript,
        "probe",
        "--browser", browser,
        "--profile-dir", racedProfile,
        "--timeout-ms", "1",
      ]),
      (error) => {
        assert.match(error.stderr, /browser-capture-timeout|browser-capture-failed/);
        return true;
      });
  }

  // Sample the process table: this is the finding under test. Removing the
  // profile says nothing about the browser that was reading it, and a launch
  // abandoned mid-flight outlives its own directory.
  const survivors = await settledProcessesMentioning(tree, 15000);
  await reapProcessesMentioning(tree);

  // An empty sample means either nothing leaked or the scan cannot see this
  // kind of process at all. Run the same scan against a process deliberately
  // launched in the leaked shape; if that comes back empty the sample above
  // was never evidence of anything.
  const control = spawn(browser, [`--user-data-dir=${profile}`],
    { detached: true, stdio: "ignore" });
  let controlSeen = [];
  try {
    const deadline = Date.now() + 10000;
    while (controlSeen.length === 0 && Date.now() < deadline) {
      controlSeen = await processCommandsMentioning(tree);
      if (controlSeen.length === 0) {
        await new Promise((resolve) => setTimeout(resolve, 50));
      }
    }
  } finally {
    try { process.kill(-control.pid, "SIGKILL"); } catch {}
    try { control.kill("SIGKILL"); } catch {}
  }
  assert.ok(
    controlSeen.length > 0,
    "survivor scan could not see its own control process, so it proves nothing");

  assert.deepEqual(
    survivors.map((found) => found.command), [],
    "capture deadline left processes running");
}));

/// A snapshot holding every place a masked string can sit, plus a clear twin.
function maskedSnapshot() {
  // strings: 0 #document 1 INPUT 2 type 3 password 4 value 5 hunter2pw
  // 6 TEXTAREA 7 DIV 8 #text 9 hunter2ts 10 none 11 disc 12 square
  // 13 hunter2div 14 text 15 PaSsWoRd 16 hunter2mixed 17 hunter2hidden
  // 18 shared-secret 19 SPAN 20 " password ". Style rows hold only
  // -webkit-text-security.
  return {
    strings: [
      "#document", "INPUT", "type", "password", "value", "hunter2pw",
      "TEXTAREA", "DIV", "#text", "hunter2ts", "none", "disc", "square",
      "hunter2div", "text", "PaSsWoRd", "hunter2mixed", "hunter2hidden",
      "shared-secret", "SPAN", " password "],
    documents: [{
      nodes: {
        // 0 #document, 1 INPUT[type=password value=hunter2pw],
        // 2 INPUT[type=text] masked by style, value hunter2ts,
        // 3 DIV masked by style, 4 its #text hunter2div,
        // 5 INPUT[type=PaSsWoRd] value hunter2mixed,
        // 6 INPUT[type=text] not laid out, value hunter2hidden,
        // 7 INPUT[type=password] holding shared-secret,
        // 8 SPAN, 9 its #text shared-secret painted in clear,
        // 10 INPUT[type=" password "], a text field in HTML, value "text".
        parentIndex: [-1, 0, 0, 0, 3, 0, 0, 0, 0, 8, 0],
        nodeType: [9, 1, 1, 1, 3, 1, 1, 1, 1, 3, 1],
        nodeName: [0, 1, 1, 7, 8, 1, 1, 1, 19, 8, 1],
        nodeValue: [-1, -1, -1, -1, 13, -1, -1, -1, -1, 18, -1],
        attributes: [[], [2, 3, 4, 5], [2, 14, 4, 9], [], [], [2, 15, 4, 16],
          [2, 14, 4, 17], [2, 3], [], [], [2, 20, 4, 14]],
        inputValue: { index: [1, 2, 5, 6, 7, 10], value: [5, 9, 16, 17, 18, 14] },
      },
      layout: {
        nodeIndex: [1, 2, 3, 4, 5, 7, 8, 9, 10],
        styles: [[11], [11], [12], [12], [11], [11], [10], [10], [10]],
        text: [-1, -1, -1, 13, -1, -1, -1, 18, -1],
      },
    }],
  };
}

test("maskSecretText masks every masked value and keeps clear text clear", () => {
  const snapshot = maskedSnapshot();
  const report = maskSecretText(snapshot, ["-webkit-text-security"]);
  const bytes = JSON.stringify(snapshot);
  for (const secret of [
    "hunter2pw", "hunter2ts", "hunter2div", "hunter2mixed", "hunter2hidden"]) {
    assert.equal(bytes.includes(secret), false, secret);
  }
  const { strings } = snapshot;
  const nodes = snapshot.documents[0].nodes;
  const layout = snapshot.documents[0].layout;
  // Chromium's glyph per keyword, one per UTF-16 code unit, so text-box
  // offsets still index the masked run.
  assert.equal(strings[nodes.inputValue.value[0]], "•".repeat(9));
  assert.equal(strings[nodes.nodeValue[4]], "■".repeat(10));
  assert.equal(strings[layout.text[3]], "■".repeat(10));
  // Positive control: the same string painted in clear by a span survives,
  // even though a password field shared its string-table entry.
  assert.equal(strings[nodes.nodeValue[9]], "shared-secret");
  assert.equal(strings[layout.text[7]], "shared-secret");
  assert.equal(strings[nodes.inputValue.value[4]], "•".repeat(13));
  // " password " is not the password state in HTML (no trimming), and
  // Chromium paints that field's value in clear.
  assert.equal(strings[nodes.inputValue.value[5]], "text");
  assert.ok(report.masked_slots >= 9);
  // Deterministic: the same input masks to the same bytes.
  const again = maskedSnapshot();
  maskSecretText(again, ["-webkit-text-security"]);
  assert.equal(JSON.stringify(again), bytes);
});

test("maskSecretText without the style column still masks password fields", () => {
  const snapshot = maskedSnapshot();
  maskSecretText(snapshot, []);
  const bytes = JSON.stringify(snapshot);
  assert.equal(bytes.includes("hunter2pw"), false);
  assert.equal(bytes.includes("hunter2mixed"), false);
  assert.equal(bytes.includes("hunter2hidden"), false);
  // Without the property a style-masked run cannot be recognised.
  assert.equal(bytes.includes("hunter2div"), true);
});
