import { spawnSync } from 'node:child_process';
import assert from 'node:assert/strict';

// Exact row identities and finite values are required before comparing samples.
function parse(text, wasm = false) {
    const lines = text.trim().split('\n');
    const profile = lines.shift().split(',');
    assert.equal(profile.length, 5, 'malformed profile');
    assert.equal(profile[0], 'profile');
    assert.ok(profile[1] && profile[2], 'missing target identity');
    assert.equal(profile[1] === 'Emscripten', wasm, 'wrong target system');
    if (wasm) assert.match(profile[2], /^wasm(32|64)$/, 'wrong Wasm architecture');
    assert.equal(profile[3], 'scalar', 'scalar reference required');
    assert.equal(profile[4], 'builtin');
    const rows = new Map();
    for (const line of lines) {
        const fields = line.split(',');
        assert.equal(fields.length, 5, 'malformed sample row');
        assert.equal(fields[0], 'sample');
        assert.match(fields[2], /^(44100|48000|96000|192000)$/);
        assert.match(fields[3], /^(0|[1-9][0-9]*)$/);
        assert.notEqual(fields[4].trim(), '');
        const value = Number(fields[4]);
        assert.ok(Number.isFinite(value), 'nonfinite sample');
        const key = fields.slice(1, 4).join(',');
        assert.ok(!rows.has(key), 'duplicate sample');
        rows.set(key, value);
    }
    const shapes = [
        ['n2', 2], ['n64', 64], ['n512', 512],
        ...['passband', 'stop30', 'stop37', 'stop45', 'stop49'].map(n => [n, 8197]),
        ...[1, 7, 64, 513, 2053].map(n => [`fir-biquad-block${n}`, 2053]),
    ];
    let expected = 0;
    for (const rate of [44100, 48000, 96000, 192000]) {
        for (const [name, count] of shapes) {
            for (let i = 0; i < count; ++i) {
                assert.ok(rows.has(`${name},${rate},${i}`), 'missing sample');
                ++expected;
            }
        }
    }
    assert.equal(rows.size, expected, 'unexpected samples');
    return rows;
}

function run(command, args, wasm = false) {
    const result = spawnSync(command, [...args, '--samples'], {
        encoding: 'utf8', timeout: 30000, maxBuffer: 32 * 1024 * 1024,
    });
    assert.ifError(result.error);
    assert.equal(result.status, 0, `corpus failed: ${result.stderr}`);
    assert.match(result.stderr, /^cases=290 failures=0 skips=0\s*$/);
    return parse(result.stdout, wasm);
}

function compare(native, wasm) {
    assert.equal(native.size, wasm.size);
    let worst = 0;
    for (const [key, a] of native) {
        assert.ok(wasm.has(key));
        const delta = Math.abs(a - wasm.get(key));
        assert.ok(Number.isFinite(delta) && delta <= 2e-6, `sample mismatch: ${key}: ${delta}`);
        worst = Math.max(worst, delta);
    }
    return worst;
}

try {
    assert.equal(process.argv.length, 4, 'usage: node compare_samples.mjs NATIVE WASM_JS');
    const native = run(process.argv[2], []);
    const wasm = run(process.execPath, [process.argv[3]], true);
    const worst = compare(native, wasm);
    // Reject a changed final sample, a missing row, and nonfinite data.
    const last = [...wasm.keys()].at(-1);
    const changed = new Map(wasm);
    changed.set(last, changed.get(last) + 0.01);
    assert.throws(() => compare(native, changed), /sample mismatch/);
    changed.delete(last);
    assert.throws(() => compare(native, changed));
    assert.throws(() => parse('profile,Darwin,arm64,scalar,builtin\nsample,n2,44100,0,NaN'), /nonfinite/);
    assert.throws(() => parse(''), /malformed/);
    console.log(JSON.stringify({ samples: native.size, max_error: worst, limit: 2e-6,
        node: process.version, failures: 0, skips: 0, negative_controls: 4 }));
} catch (error) {
    console.error(error.message);
    process.exitCode = 1;
}
