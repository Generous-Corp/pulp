import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";
import * as runtime from "@danielraffel/web-player";

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const declaration = readFileSync(join(root, "src/index.d.ts"), "utf8");
const declaredValues = [
  ...declaration.matchAll(/^export (?:function|class) (\w+)/gm),
].map((match) => match[1]);
declaredValues.push("mountShell", "default");
assert.deepEqual([...new Set(declaredValues)].sort(), Object.keys(runtime).sort(),
  "every declared root value must have a runtime export and vice versa");
assert.equal(typeof runtime.mountDemo, "function");
console.log("web package runtime exports match root declarations: ok");
