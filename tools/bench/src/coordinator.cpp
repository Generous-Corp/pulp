#include <pulp/bench/bench.hpp>

#include <algorithm>
#include <exception>

namespace pulp::bench {
RunResult run_chunk(Batch& batch, const Hooks& hooks) {
    const auto& p = batch.plan;
    if (auto error = validate_plan(p))
        return {2, false, *error};
    if (!hooks.acquire || !hooks.release || !hooks.gate || !hooks.worker || !hooks.monotonic_ms ||
        !hooks.append)
        return {2, false, "missing coordinator hook"};
    int cursor = 0;
    for (const auto& c : batch.chunks) {
        if (c.status == "void")
            return {1, false, "void batch cannot be resumed; start a new batch"};
        if (c.status == "complete")
            cursor = c.next_pair;
    }
    const int total = p.pairs * static_cast<int>(p.configs.size());
    if (cursor == total)
        return {0, true, "already complete"};
    Chunk chunk;
    chunk.id = static_cast<int>(batch.chunks.size());
    chunk.first_pair = cursor;
    chunk.next_pair = cursor;
    // True only once a begin record is durably in the journal; an end record
    // without a begin makes the journal unreplayable.
    bool acquired = false, persisted = false;
    const auto start = hooks.monotonic_ms();
    const auto deadline = start + static_cast<std::int64_t>(p.chunk_minutes) * 60'000 - 10'000;
    int code = 0;
    auto finish = [&](int exit_code, const std::string& reason) {
        if (acquired) {
            acquired = false;
            bool released = false;
            try {
                released = hooks.release();
            } catch (const std::exception&) {
            }
            if (!released) {
                exit_code = 2;
                chunk.reason = "gate lock release failed";
            }
        }
        if (chunk.reason.empty())
            chunk.reason = reason;
        chunk.status = exit_code == 0   ? "complete"
                       : exit_code == 1 ? "void"
                       : exit_code == 3 ? "unavailable"
                                        : "error";
        bool sealed = false;
        if (persisted) {
            try {
                sealed = hooks.append(chunk_end_json(chunk));
            } catch (const std::exception&) {
            }
        }
        if (!sealed) {
            chunk.status = "interrupted";
            exit_code = 2;
            chunk.reason = "journal append failed";
        }
        batch.chunks.push_back(chunk);
        return RunResult{exit_code, exit_code == 0 && chunk.next_pair == total, chunk.reason};
    };
    try {
        if (!hooks.acquire()) {
            persisted = hooks.append(chunk_begin_json(chunk));
            return finish(1, "external gate acquisition failed");
        }
        acquired = true;
        if (!hooks.append(chunk_begin_json(chunk)))
            return finish(2, "journal begin failed");
        persisted = true;
        const auto run_pair = [&](int config, int pair, const std::string& control) {
            for (auto request : pair_schedule(config, pair, control)) {
                bool accepted = false;
                for (int attempt = 0; attempt < p.max_attempts && !accepted; ++attempt) {
                    if (hooks.monotonic_ms() + p.worker_timeout_ms >= deadline) {
                        code = 1;
                        chunk.reason = "chunk deadline reached inside controls or pair";
                        return false;
                    }
                    request.timeout_ms = p.worker_timeout_ms;
                    Row row;
                    row.request = request;
                    row.attempt = attempt;
                    row.before = hooks.gate();
                    if (gate_failures(p.gate, row.before).empty()) {
                        if (hooks.monotonic_ms() + p.worker_timeout_ms >= deadline) {
                            code = 1;
                            chunk.reason = "gate consumed remaining chunk budget";
                            return false;
                        }
                        row.worker = hooks.worker(p, request);
                        row.after = hooks.gate();
                        const bool onscreen =
                            p.allow_onscreen &&
                            (std::find(p.suites.begin(), p.suites.end(), "editor") !=
                                 p.suites.end() ||
                             std::find(p.suites.begin(), p.suites.end(), "memory") !=
                                 p.suites.end() ||
                             std::find(p.suites.begin(), p.suites.end(), "idle") != p.suites.end());
                        const bool expected_occlusion =
                            control == "occluded" && request.side == 'B';
                        accepted =
                            row.worker.exit_code == 0 && gate_failures(p.gate, row.after).empty() &&
                            hooks.monotonic_ms() < deadline &&
                            (!onscreen || (row.worker.input_idle_throughout &&
                                           (expected_occlusion || row.worker.visible_throughout)));
                    } else
                        row.worker.reason = "pre-run gate failed; worker not launched";
                    row.accepted = accepted;
                    chunk.rows.push_back(row);
                    if (!hooks.append(row_json(chunk.id, row))) {
                        code = 2;
                        persisted = false;
                        return false;
                    }
                    // Only a launched worker can report missing implementation/instrument.
                    if (gate_failures(p.gate, row.before).empty() && row.worker.exit_code != 0) {
                        code = row.worker.exit_code;
                        chunk.reason = row.worker.reason;
                        return false;
                    }
                }
                if (!accepted) {
                    code = 1;
                    chunk.reason = "quiet or visibility gate retry cap exceeded";
                    return false;
                }
            }
            return true;
        };
        if (!p.fairness_only) {
            const int control_config = cursor / p.pairs;
            for (const auto& control : required_controls(p))
                for (int pair = 0; pair < p.pairs; ++pair)
                    if (!run_pair(control_config, pair, control))
                        return finish(code, chunk.reason);
            const auto controls = evaluate_controls(p, chunk);
            if (controls.empty() || std::any_of(controls.begin(), controls.end(),
                                                [](const auto& c) { return c.status == "blind"; }))
                return finish(1, "control blind; chunk void and verdict table withheld");
        }
        if (p.controls_only) {
            chunk.next_pair = (cursor / p.pairs + 1) * p.pairs;
            return finish(0, "control chunk complete");
        }
        while (chunk.next_pair < (cursor / p.pairs + 1) * p.pairs) {
            // Reserve both full worker budgets before starting a pair. Never
            // hold a half pair across chunk leases or resume boundaries.
            if (hooks.monotonic_ms() + 2LL * p.worker_timeout_ms >= deadline) {
                if (chunk.next_pair == cursor)
                    return finish(1, "chunk cannot fit controls and one pair");
                return finish(0, "chunk complete; resume to continue");
            }
            const int config = chunk.next_pair / p.pairs, pair = chunk.next_pair % p.pairs;
            if (!run_pair(config, pair, "comparison"))
                return finish(code, chunk.reason);
            ++chunk.next_pair;
        }
        return finish(0, "batch complete");
    } catch (const std::exception& e) {
        return finish(2, std::string("coordinator error: ") + e.what());
    }
}
} // namespace pulp::bench
