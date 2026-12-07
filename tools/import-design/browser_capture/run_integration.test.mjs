// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import test from "node:test";

import { BASE_CAPTURE_DEADLINE_MS, captureDeadlineMs } from "./capture_integration_support.mjs";
import {
  availableCores,
  governedCores,
  UNGOVERNED_CORE_CAP,
  CORES_PER_BROWSER,
  declaredMemoryMb,
  integrationConcurrency,
  MEMORY_MB_PER_BROWSER,
} from "./run_integration.mjs";

test("a 3-vCPU gate VM runs the browser files one at a time", () => {
  assert.equal(integrationConcurrency(availableCores({ TARTCI_GUEST_CORES: "3" }, 28), 6), 1);
  assert.equal(integrationConcurrency(1, 6), 1);
});

test("each concurrent browser file gets two cores", () => {
  assert.equal(CORES_PER_BROWSER, 2);
  assert.equal(integrationConcurrency(availableCores({ TARTCI_GUEST_CORES: "6" }, 2), 6), 3);
  assert.equal(integrationConcurrency(availableCores({ TARTCI_GUEST_CORES: "12" }, 2), 6), 6);
});

test("a declared memory lease can only narrow the width", () => {
  assert.equal(MEMORY_MB_PER_BROWSER, 2048);
  assert.equal(integrationConcurrency(12, 6, 16384), 6);
  assert.equal(integrationConcurrency(12, 6, 8192), 4);
  assert.equal(integrationConcurrency(12, 6, 1024), 1);
  assert.equal(integrationConcurrency(3, 6, 65536), 1);
  assert.equal(declaredMemoryMb({ TARTCI_GUEST_MEM_MB: "10240" }), 10240);
  assert.equal(declaredMemoryMb({ TARTCI_GUEST_MEM_MB: "" }), undefined);
  assert.equal(declaredMemoryMb({}), undefined);
});

test("the width never exceeds the number of files", () => {
  assert.equal(integrationConcurrency(28, 6), 6);
  assert.equal(integrationConcurrency(12, 2), 2);
});

test("without any governed share the suite takes a small fixed share, not the hardware", () => {
  assert.equal(UNGOVERNED_CORE_CAP, 4);
  assert.deepEqual(governedCores({}, 18), { cores: 4, source: "ungoverned" });
  assert.equal(governedCores({}, 64).cores, 4);
  assert.equal(governedCores({}, 8).cores, 2);
  assert.equal(governedCores({}, 2).cores, 1);
  // Nine files on an 18-core shared host run two at a time, not nine.
  assert.equal(integrationConcurrency(availableCores({}, 18), 9), 2);
  for (const bad of ["", "zero", "0", "-3"]) {
    assert.equal(availableCores({ TARTCI_GUEST_CORES: bad }, 16), 4, bad);
  }
});

test("a governed share wins, in lease, build-jobs, ctest order", () => {
  assert.deepEqual(governedCores({ TARTCI_GUEST_CORES: "6", PULP_BUILD_JOBS: "2" }, 18),
    { cores: 6, source: "TARTCI_GUEST_CORES" });
  assert.deepEqual(governedCores({ PULP_BUILD_JOBS: "6", CTEST_PARALLEL_LEVEL: "2" }, 18),
    { cores: 6, source: "PULP_BUILD_JOBS" });
  assert.deepEqual(governedCores({ CTEST_PARALLEL_LEVEL: "4" }, 18),
    { cores: 4, source: "CTEST_PARALLEL_LEVEL" });
  assert.equal(governedCores({ PULP_BUILD_JOBS: "64" }, 8).cores, 8);
});

test("the capture deadline grows with the browsers in flight", () => {
  assert.equal(BASE_CAPTURE_DEADLINE_MS, 30000);
  assert.equal(captureDeadlineMs({}), 30000);
  assert.equal(captureDeadlineMs({ PULP_BROWSER_CAPTURE_CONCURRENCY: "1" }), 30000);
  assert.equal(captureDeadlineMs({ PULP_BROWSER_CAPTURE_CONCURRENCY: "2" }), 45000);
  assert.equal(captureDeadlineMs({ PULP_BROWSER_CAPTURE_CONCURRENCY: "9" }), 150000);
  assert.equal(captureDeadlineMs({ PULP_BROWSER_CAPTURE_CONCURRENCY: "x" }), 30000);
});

test("the launcher passes the derived width to node --test and its exit status back", () => {
  const launcher = fileURLToPath(new URL("./run_integration.mjs", import.meta.url));
  const dir = mkdtempSync(path.join(os.tmpdir(), "pulp-run-integration-"));
  try {
    const passing = path.join(dir, "passing.test.mjs");
    const failing = path.join(dir, "failing.test.mjs");
    writeFileSync(passing, 'import test from "node:test";\ntest("ok", () => {});\n');
    writeFileSync(failing, 'import test from "node:test";\n' +
      'test("no", () => { throw new Error("deliberate"); });\n');
    // NODE_TEST_CONTEXT would make the nested `node --test` report to this
    // runner instead of exiting with its own status, as it does under ctest.
    // The gate VM's own lease must not leak in either: each run below declares
    // exactly the cores and memory it is asserting about.
    const {
      NODE_TEST_CONTEXT: _nested,
      TARTCI_GUEST_CORES: _cores,
      TARTCI_GUEST_MEM_MB: _memory,
      PULP_BUILD_JOBS: _jobs,
      CTEST_PARALLEL_LEVEL: _parallel,
      PULP_BROWSER_CAPTURE_CONCURRENCY: _width,
      ...env
    } = process.env;
    const run = (files, cores, memoryMb) => spawnSync(process.execPath, [launcher, ...files], {
      encoding: "utf8",
      env: {
        ...env,
        TARTCI_GUEST_CORES: cores,
        ...(memoryMb === undefined ? {} : { TARTCI_GUEST_MEM_MB: memoryMb }),
      },
    });
    // Two files that each log start, wait, then log end: one at a time the
    // log interleaves s,e,s,e; in flight together it reads s,s,e,e. This
    // observes the width node actually used, not the launcher's banner.
    const log = path.join(dir, "order.log");
    const slow = [1, 2].map((i) => {
      const file = path.join(dir, `slow${i}.test.mjs`);
      writeFileSync(file, 'import test from "node:test";\n' +
        'import { appendFileSync } from "node:fs";\n' +
        `test("slow", async () => { appendFileSync(${JSON.stringify(log)}, "s"); ` +
        "await new Promise((r) => setTimeout(r, 1500)); " +
        `appendFileSync(${JSON.stringify(log)}, "e"); });\n`);
      return file;
    });
    const small = run(slow, "3");
    assert.match(small.stdout, /--test-concurrency=1 \(cores=3 from TARTCI_GUEST_CORES\)/);
    assert.equal(small.status, 0);
    assert.equal(readFileSync(log, "utf8"), "sese");
    rmSync(log);
    const wide = run([...slow, passing, failing], "12");
    assert.match(wide.stdout, /--test-concurrency=4 \(cores=12 from TARTCI_GUEST_CORES\)/);
    assert.notEqual(wide.status, 0);
    assert.equal(readFileSync(log, "utf8"), "ssee");
    rmSync(log);
    // A declared memory lease narrows the width and is named in the banner.
    const leased = run(slow, "12", "2048");
    assert.match(leased.stdout, /--test-concurrency=1 \(cores=12 from TARTCI_GUEST_CORES, mem_mb=2048\)/);
    assert.equal(leased.status, 0);
    assert.equal(readFileSync(log, "utf8"), "sese");
    assert.equal(spawnSync(process.execPath, [launcher], { env }).status, 2);
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});
