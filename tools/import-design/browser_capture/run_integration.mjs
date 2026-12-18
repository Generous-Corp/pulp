// SPDX-License-Identifier: MIT
// Runs the real-browser integration files under `node --test` with a file
// concurrency sized to the machine that runs them.
//
// Every concurrent file drives its own Chrome. Two browser processes per three
// guest cores keeps Chrome's compositor responsive under the capture deadline,
// including the 8-core merge-group runner where four processes previously
// starved a resize-sensitive capture. The width is decided when the suite runs,
// not when it is configured, so a build directory configured on one VM shape
// can be tested on another. Memory bounds it too: a concurrent Chrome is given
// MEMORY_MB_PER_BROWSER of the guest's declared lease.
import { spawnSync } from "node:child_process";
import os from "node:os";
import process from "node:process";
import { fileURLToPath } from "node:url";

export const CORES_PER_BROWSER = 3;
export const MEMORY_MB_PER_BROWSER = 2048;

// The cores the suite may use: the tartci guest's lease when it publishes one,
// otherwise what Node reports for this process.
export function availableCores(env = process.env, available = os.availableParallelism()) {
  const guest = Number.parseInt(env.TARTCI_GUEST_CORES ?? "", 10);
  if (Number.isInteger(guest) && guest > 0) {
    return guest;
  }
  return available;
}

// The guest's declared memory lease, or undefined when none is declared.
export function declaredMemoryMb(env = process.env) {
  const memory = Number.parseInt(env.TARTCI_GUEST_MEM_MB ?? "", 10);
  return Number.isInteger(memory) && memory > 0 ? memory : undefined;
}

export function integrationConcurrency(cores, fileCount = Infinity, memoryMb = undefined) {
  let width = Math.floor(cores / CORES_PER_BROWSER);
  if (memoryMb !== undefined) {
    width = Math.min(width, Math.floor(memoryMb / MEMORY_MB_PER_BROWSER));
  }
  return Math.max(1, Math.min(width, fileCount));
}

function main(files) {
  if (files.length === 0) {
    process.stderr.write("run_integration.mjs: no test files given\n");
    return 2;
  }
  const cores = availableCores();
  const memoryMb = declaredMemoryMb();
  const concurrency = integrationConcurrency(cores, files.length, memoryMb);
  process.stdout.write(`[browser-capture] ${files.length} integration file(s), ` +
    `--test-concurrency=${concurrency} (cores=${cores}` +
    `${memoryMb === undefined ? "" : `, mem_mb=${memoryMb}`})\n`);
  const result = spawnSync(process.execPath,
    ["--test", `--test-concurrency=${concurrency}`, ...files], { stdio: "inherit" });
  if (result.error) {
    process.stderr.write(`run_integration.mjs: ${result.error.message}\n`);
    return 1;
  }
  return result.status ?? 1;
}

if (process.argv[1] === fileURLToPath(import.meta.url)) {
  process.exitCode = main(process.argv.slice(2));
}
