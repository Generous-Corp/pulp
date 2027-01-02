# Web artifact size gate

`size_report.py` measures every `.wasm` file and the browser glue modules under
a built example directory. It records raw and deterministic gzip sizes:

```sh
python3 tools/web/size_report.py build/web \
  --output build/web-size.json \
  --budget tools/web/size-budget.json --check
```

The budget is JSON with `schemaVersion: 1`. `defaults` applies to every
artifact; `artifacts` can override limits by report-relative path. A limit of
`0` is intentional in the checked-in example: it makes an unmeasured budget
fail closed until a build owner records an explicit measured allowance.

```json
{
  "schemaVersion": 1,
  "defaults": {"rawBytes": 5000000, "gzipBytes": 1500000},
  "artifacts": {
    "example/wam-dsp.js": {"rawBytes": 1200000, "gzipBytes": 350000}
  }
}
```

The WAM browser glue has one canonical source under
`core/format/src/wasm/`. Check the generated player copy with:

```sh
python3 tools/web/sync_glue.py
```

Regenerate it after a source change with `--write`; CI should run the check
without `--write` so an accidental hand edit fails closed.
