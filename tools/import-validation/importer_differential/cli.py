"""Command-line entrypoint for the importer differential lab."""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import statistics
import sys
from pathlib import Path
from typing import Any

# The development wrapper is invoked by path, so the repository root is not
# otherwise guaranteed to be importable.
_REPO_ROOT = Path(__file__).resolve().parents[3]
if str(_REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(_REPO_ROOT))

from .core import (
    LabError,
    TIMING_BUDGET_KEYS,
    aggregate_reports,
    compare_one,
    sha256_file,
    source_files,
    write_json,
)
from .aggregate import percentile
from .reports import format_corpus_summary, format_summary
from .rescore import replay, rescore_corpus
from tools.harness.differential.contract import normalize_report


def viewport_size(value: str) -> dict[str, int]:
    match = re.fullmatch(r"([1-9][0-9]*)x([1-9][0-9]*)", value)
    if not match:
        raise argparse.ArgumentTypeError("must be WIDTHxHEIGHT in CSS px, e.g. 1280x1127")
    return {"width": int(match.group(1)), "height": int(match.group(2))}


def pillow_missing() -> bool:
    """Every comparison reads PNGs; say so once instead of failing each fixture."""
    try:
        import PIL.Image  # noqa: F401
    except ImportError:
        print("importer_differential_lab: Pillow is required to compare renders; "
              "install the pinned visual dependencies with "
              "`tools/ci/install_visual_python_deps.sh` (or `mise run visual-deps`)",
              file=sys.stderr)
        return True
    return False


def positive_int(value: str) -> int:
    parsed = int(value)
    if parsed <= 0:
        raise argparse.ArgumentTypeError("must be greater than zero")
    return parsed


def command_compare(args: argparse.Namespace) -> int:
    if pillow_missing():
        return 2
    try:
        budgets = read_timing_budgets(getattr(args, "timing_budget", None))
        report = compare_one(
            args.importer.resolve(), args.observer.resolve(),
            args.file.resolve(), args.output.resolve(), args.timeout_seconds,
            args.from_source, args.browser.resolve() if args.browser else None,
            fixture_metadata=viewport_metadata(args),
            cache_state=args.cache_state, timing_budgets_ms=budgets,
            emitter=getattr(args, "emitter", "native"))
    except (LabError, OSError, ValueError, json.JSONDecodeError) as exc:
        error = sanitized_error(
            exc, [args.importer.resolve(), args.observer.resolve(),
                  args.file.resolve(), args.output.resolve()])
        print(f"importer_differential_lab: {error}", file=sys.stderr)
        return 2
    print(format_summary(report))
    return 1 if report["timing_budget"]["status"] == "fail" else 0


def viewport_metadata(args: argparse.Namespace) -> dict[str, Any] | None:
    return {"viewport": args.viewport} if getattr(args, "viewport", None) else None


def command_corpus(args: argparse.Namespace) -> int:
    if pillow_missing():
        return 2
    if args.manifest:
        manifest_path = args.manifest.resolve()
        manifest = json.loads(manifest_path.read_text())
        if manifest.get("schema") not in {"pulp-importer-differential-manifest-v1", "pulp-canvas-svg-differential-manifest-v1"}:
            print("importer_differential_lab: unsupported manifest schema",
                  file=sys.stderr)
            return 2
        fixtures = [
            (entry["id"], (manifest_path.parent / entry["source"]).resolve(), entry)
            for entry in manifest.get("fixtures", [])
        ]
    else:
        input_root = args.input.resolve()
        # Exclusion is relative to the root, so `--input .../holdout` asks for it.
        fixtures = [
            (path.relative_to(input_root).as_posix(), path, None)
            for path in source_files(input_root, args.include_holdout)]
    if not fixtures:
        print("importer_differential_lab: corpus contains no supported sources",
              file=sys.stderr)
        return 2
    output = args.output.resolve()
    try:
        budgets = read_timing_budgets(getattr(args, "timing_budget", None))
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"importer_differential_lab: {exc}", file=sys.stderr)
        return 2
    output.mkdir(parents=True, exist_ok=True)
    reports: list[dict] = []
    failures: list[dict[str, str]] = []
    for index, (fixture_id, source, metadata) in enumerate(fixtures, 1):
        slug = re.sub(r"[^A-Za-z0-9._-]+", "-", fixture_id)
        print(f"[{index}/{len(fixtures)}] {fixture_id}", flush=True)
        try:
            fixture_output = (
                output / "fixtures" / f"{slug}-{sha256_file(source)[:12]}")
            reports.append(compare_one(
                args.importer.resolve(), args.observer.resolve(), source,
                fixture_output, args.timeout_seconds,
                metadata.get("from", args.from_source) if metadata else args.from_source,
                args.browser.resolve() if args.browser else None, metadata,
                metadata.get("cache_state", args.cache_state) if metadata else args.cache_state,
                budgets, emitter=getattr(args, "emitter", "native")))
        except (LabError, OSError, ValueError, json.JSONDecodeError) as exc:
            failures.append({
                "fixture_id": fixture_id,
                "error": sanitized_error(
                    exc, [source, output, args.importer.resolve(),
                          args.observer.resolve()]),
            })
            if args.fail_fast:
                break
    aggregate = aggregate_reports(reports, len(failures))
    aggregate["failures"] = failures
    write_json(output / "report.json", aggregate)
    # P1-B consumes the existing execution artifacts; this is an additional
    # stable receipt, never a second renderer or comparison implementation.
    if args.manifest:
        manifest_path = args.manifest.resolve()
        manifest_doc = json.loads(manifest_path.read_text())
        if manifest_doc.get("schema") == "pulp-canvas-svg-differential-manifest-v1":
            browser_observations = {}
            native_observations = {}
            for report in reports:
                fixture_id = (report.get("fixture") or {}).get("id")
                if not fixture_id:
                    continue
                evidence = ["browser/browser.png", "browser/dom-snapshot.json"]
                browser_observations[fixture_id] = {"status": "pass", "evidence": evidence}
                findings = []
                for classification in report.get("classifications", []):
                    kind = classification.get("kind")
                    mapping = {"dropped-material": "dropped-material", "geometry": "wrong-geometry", "visual": "wrong-pixels", "unsupported-behavior": "unsupported-behavior"}
                    if kind in mapping:
                        findings.append({"kind": mapping[kind], "message": classification.get("detail", kind)})
                native_observations[fixture_id] = {
                    "status": "fail" if findings else "pass",
                    "findings": findings,
                    "evidence": ["candidate/render.png", "comparison/report.json"] if not findings else ["comparison/report.json"],
                }
            contract = normalize_report(manifest_path, browser=browser_observations, native=native_observations)
            (output / "differential-report.json").write_text(contract.to_json(), encoding="utf-8")
    (output / "summary.md").write_text(format_corpus_summary(aggregate))
    print(format_corpus_summary(aggregate))
    if failures:
        print(f"{len(failures)} fixture(s) failed; see report.json", file=sys.stderr)
    budget_failed = any(
        report.get("timing_budget", {}).get("status") == "fail"
        for report in reports)
    return 1 if failures or budget_failed else 0


def sanitized_error(error: Exception, paths: list[Path]) -> str:
    text = str(error)
    for path in paths:
        text = text.replace(str(path), f"<{path.name}>")
    return text


def timing_summary(reports: list[dict[str, Any]]) -> dict[str, Any]:
    """Summarize a set of importer runs without assigning cache state.

    A benchmark invocation has one caller-declared cache state for every run.
    The position of a run in the sequence is not evidence that it was cold or
    warm, so this helper deliberately only reports the timing distribution.
    """
    if not reports:
        raise ValueError("timing summary requires at least one report")
    browser = [report["timings"]["browser_import_ms"] for report in reports]
    native = [report["timings"]["native_total_ms"] for report in reports]
    return {
        "browser_import_p50_ms": round(statistics.median(browser), 1),
        "browser_import_p95_ms": percentile(browser, 0.95),
        "native_total_p50_ms": round(statistics.median(native), 1),
        "native_total_p95_ms": percentile(native, 0.95),
        "p50_ms_saved": round(
            statistics.median(browser) - statistics.median(native), 1),
    }


def cache_bucket(
    reports: list[dict[str, Any]], declared_state: str, bucket_state: str
) -> dict[str, Any]:
    """Return a cache bucket only when the caller declared that state.

    ``command_benchmark`` runs the same transaction shape for every sample.
    A first run is not inherently cold and a later run is not inherently warm;
    callers that need both states must run separate, explicitly labelled
    campaigns.  Keeping an unverified bucket in the receipt preserves the v1
    shape while preventing positional samples from becoming cache claims.
    """
    if declared_state == bucket_state:
        return {
            "status": "measured",
            "cache_state": bucket_state,
            **timing_summary(reports),
        }
    return {
        "status": "unverified",
        "cache_state": declared_state,
        "reason": (
            f"runs were declared {declared_state}; {bucket_state} was not "
            "measured and cannot be inferred from run order"
        ),
    }


DETERMINISM_FIELDS = (
    "source_sha256",
    "importer_sha256",
    "observer_sha256",
    "browser_capture_canonical_sha256",
    "native_capture_canonical_sha256",
    "browser_snapshot_semantic_sha256",
    "native_snapshot_semantic_sha256",
    "browser_screenshot_sha256",
    "native_render_sha256",
    "native_layout_sha256",
    "native_render_receipt_sha256",
    "platform_fonts_sha256",
    "native_platform_fonts_sha256",
    "interaction_plan_sha256",
)


def determinism_receipt(reports: list[dict[str, Any]]) -> dict[str, Any]:
    """Require three identical authenticated run digests before promotion.

    A repeated process invocation is not evidence of deterministic rendering
    unless the source, browser capture, native capture, PNG, layout, and Skia
    receipt digests all agree. Fewer than three runs remains explicitly
    unverified so existing exploratory one- and two-run calls stay diagnostic.
    """
    if len(reports) < 3:
        return {
            "schema": "pulp-importer-differential-determinism-v1",
            "status": "unverified",
            "required_runs": 3,
            "runs": len(reports),
            "reason": "three runs are required before determinism can be claimed",
        }
    run_digests: list[dict[str, str]] = []
    missing: dict[int, list[str]] = {}
    for index, report in enumerate(reports, 1):
        integrity = report.get("integrity")
        if not isinstance(integrity, dict):
            missing[index] = list(DETERMINISM_FIELDS)
            continue
        digest = {field: integrity.get(field) for field in DETERMINISM_FIELDS}
        absent = [field for field, value in digest.items() if not isinstance(value, str) or not value]
        if absent:
            missing[index] = absent
        else:
            run_digests.append(digest)
    if missing:
        return {
            "schema": "pulp-importer-differential-determinism-v1",
            "status": "unverified",
            "required_runs": 3,
            "runs": len(reports),
            "missing_fields": {str(index): fields for index, fields in missing.items()},
            "reason": "one or more runs lack authenticated integrity digests",
        }
    agreed = all(digest == run_digests[0] for digest in run_digests[1:])
    return {
        "schema": "pulp-importer-differential-determinism-v1",
        "status": "pass" if agreed else "fail",
        "required_runs": 3,
        "runs": len(reports),
        "fields": list(DETERMINISM_FIELDS),
        "run_digests": run_digests,
        "reason": "all authenticated run digests agree" if agreed else "authenticated run digests disagree",
    }


def command_benchmark(args: argparse.Namespace) -> int:
    if pillow_missing():
        return 2
    output = args.output.resolve()
    reports = []
    try:
        budgets = read_timing_budgets(getattr(args, "timing_budget", None))
        for index in range(args.runs):
            print(f"[{index + 1}/{args.runs}] benchmark", flush=True)
            reports.append(compare_one(
                args.importer.resolve(), args.observer.resolve(),
                args.file.resolve(), output / "runs" / str(index + 1),
                args.timeout_seconds, args.from_source,
                args.browser.resolve() if args.browser else None,
                fixture_metadata=viewport_metadata(args),
                cache_state=args.cache_state,
                timing_budgets_ms=budgets, emitter=getattr(args, "emitter", "native")))
    except (LabError, OSError, ValueError, json.JSONDecodeError) as exc:
        error = sanitized_error(
            exc, [args.importer.resolve(), args.observer.resolve(),
                  args.file.resolve(), args.output.resolve()])
        print(f"importer_differential_lab: {error}", file=sys.stderr)
        return 2
    repeat_reports = reports[1:]
    timing_reports = repeat_reports or reports
    benchmark = {
        "schema": "pulp-importer-differential-benchmark-v1",
        "version": 1,
        "runs": len(reports),
        "provenance": {
            "fixture": reports[0].get("fixture"),
            "source": reports[0].get("source"),
            "oracle": reports[0].get("oracle"),
            "importer_sha256": sha256_file(args.importer.resolve()),
            "observer_sha256": sha256_file(args.observer.resolve()),
            "host": {
                "system": platform.system(),
                "release": platform.release(),
                "machine": platform.machine(),
                "processor": platform.processor() or "unknown",
                "cpu_count": os.cpu_count(),
            },
            "cache_model": "caller-declared; browser and native run sequentially per trial",
        },
        "run_receipts": [
            {"run": index + 1,
             "cache_state": report["observability"]["cache_state"]["identity"],
             "report": f"runs/{index + 1}/comparison/report.json",
             "render_receipt": f"runs/{index + 1}/candidate/render-receipt.json",
             "promotion": report.get("promotion"),
             "fidelity": report.get("comparison")}
            for index, report in enumerate(reports)
        ],
        "determinism": determinism_receipt(reports),
        # Keep these v1 keys for readers of existing receipts, but populate a
        # bucket only when every run was explicitly declared in that state.
        # Run position is recorded separately and is never called cold/warm.
        "cold": cache_bucket(reports, args.cache_state, "cold"),
        "warm": cache_bucket(reports, args.cache_state, "warm"),
        "first_invocation": reports[0]["timings"],
        "repeat_runs": (
            timing_summary(repeat_reports)
            if repeat_reports
            else {
                "status": "unavailable",
                "reason": "benchmark has no repeat run",
            }
        ),
        "observability": {
            "ttfp": {"value_ms": None, "status": "unverified"},
            "ttni": {"p50_ms": None, "p95_ms": None, "status": "unverified"},
            "ttni_proxy": {"p50_ms": round(statistics.median(
                [report["observability"]["ttni_proxy"]["value_ms"] for report in timing_reports]), 1),
                     "p95_ms": percentile(
                         [report["observability"]["ttni_proxy"]["value_ms"] for report in timing_reports], 0.95),
                     "status": "measured"},
            "ifnf": {"value_ms": None, "status": "readback-only"},
            "cache_states": [report["observability"]["cache_state"]["identity"] for report in reports],
        },
        "timing_budget": {
            "status": "fail" if any(
                report["timing_budget"]["status"] == "fail" for report in reports)
                else ("pass" if budgets else "not-requested"),
            "budgets_ms": budgets or {},
            "failed_runs": [index + 1 for index, report in enumerate(reports)
                            if report["timing_budget"]["status"] == "fail"],
        },
    }
    write_json(output / "benchmark.json", benchmark)
    print(json.dumps(benchmark, indent=2))
    return 1 if benchmark["timing_budget"]["status"] == "fail" or benchmark["determinism"]["status"] == "fail" else 0


def read_timing_budgets(path: Path | None) -> dict[str, int] | None:
    if path is None:
        return None
    document = json.loads(path.resolve().read_text())
    if not isinstance(document, dict):
        raise ValueError("timing budget must be a JSON object")
    unknown = sorted(set(document) - set(TIMING_BUDGET_KEYS))
    if unknown:
        raise ValueError(f"timing budget has unknown metric(s): {', '.join(unknown)}")
    budgets: dict[str, int] = {}
    for key, value in document.items():
        if not isinstance(value, int) or isinstance(value, bool) or value <= 0:
            raise ValueError(f"timing budget {key} must be a positive integer in milliseconds")
        budgets[key] = value
    if not budgets:
        raise ValueError("timing budget must contain at least one metric")
    return budgets


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Compare Pulp's native HTML importer against Chromium")
    subparsers = parser.add_subparsers(dest="command", required=True)

    def shared(subparser: argparse.ArgumentParser) -> None:
        subparser.add_argument("--importer", type=Path, required=True)
        subparser.add_argument("--observer", type=Path, required=True)
        subparser.add_argument("--browser", type=Path)
        subparser.add_argument(
            "--from", dest="from_source", default="claude",
            choices=("claude", "html", "stitch"))
        subparser.add_argument("--timeout-seconds", type=positive_int, default=60)
        subparser.add_argument(
            "--cache-state", choices=("cold", "warm", "unknown"), default="unknown",
            help="caller-declared cache state; never inferred from timing")
        subparser.add_argument(
            "--timing-budget", type=Path,
            help="JSON object of caller-supplied importer timing budgets in milliseconds")
        subparser.add_argument(
            "--emitter", choices=("native", "js"), default="native",
            help="render the candidate IR through the native materializer (default) or "
                 "through the ui.js program it emits")

    compare = subparsers.add_parser("compare")
    shared(compare)
    compare.add_argument("--file", type=Path, required=True)
    compare.add_argument("--output", type=Path, required=True)
    compare.add_argument("--viewport", type=viewport_size,
                         help="WIDTHxHEIGHT CSS px viewport (default 1280x800)")
    compare.set_defaults(func=command_compare)

    corpus = subparsers.add_parser("analyze-corpus")
    shared(corpus)
    inputs = corpus.add_mutually_exclusive_group(required=True)
    inputs.add_argument("--input", type=Path)
    inputs.add_argument("--manifest", type=Path)
    corpus.add_argument("--output", type=Path, required=True)
    corpus.add_argument("--fail-fast", action="store_true")
    corpus.add_argument("--include-holdout", action="store_true",
                        help="with --input, also score fixtures under holdout/ directories")
    corpus.set_defaults(func=command_corpus)

    benchmark = subparsers.add_parser("benchmark")
    shared(benchmark)
    benchmark.add_argument("--file", type=Path, required=True)
    benchmark.add_argument("--output", type=Path, required=True)
    benchmark.add_argument("--runs", type=positive_int, default=5)
    benchmark.add_argument("--viewport", type=viewport_size,
                           help="WIDTHxHEIGHT CSS px viewport (default 1280x800)")
    benchmark.set_defaults(func=command_benchmark)

    rescore = subparsers.add_parser(
        "rescore", help="replay a finished corpus's artifacts through the scorer")
    rescore.add_argument("--corpus", type=Path, required=True)
    rescore.add_argument("--output", type=Path, required=True)
    rescore.add_argument(
        "--fixture-sources", type=Path,
        default=_REPO_ROOT / "test" / "fixtures" / "import-differential",
        help="directory holding the interaction plans fixtures name")
    rescore.set_defaults(func=command_rescore)
    return parser


def command_rescore(args: argparse.Namespace) -> int:
    try:
        receipt = rescore_corpus(
            args.corpus.resolve(), args.output.resolve(),
            args.fixture_sources.resolve())
    except (LabError, OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"importer_differential_lab: {exc}", file=sys.stderr)
        return 2
    for name, row in receipt["fixtures"].items():
        print(f"{row['report_sha256']}  {name}")
    for name in receipt["skipped_without_report"]:
        print(f"skipped (no stored report)  {name}")
    return 0


def main() -> int:
    # The rescore replay stands in for the importer and observer processes, so
    # it takes their argv verbatim instead of going through argparse.
    if len(sys.argv) > 2 and sys.argv[1] == "replay-artifact":
        return replay(sys.argv[2], sys.argv[3:])
    args = build_parser().parse_args()
    return args.func(args)
