#include "analysis_detail.hpp"
#include "json_detail.hpp"
#include <pulp/bench/bench.hpp>

#include <algorithm>
#include <iomanip>
#include <locale>
#include <map>
#include <sstream>

namespace pulp::bench {
namespace {
using namespace json_detail;
bool optional_startup_metric(const std::string& metric) {
    return metric.starts_with("startup.warm.");
}
std::string md(std::string s) {
    std::string result;
    for (char c : s) {
        if (c == '|' || c == '`' || c == '<' || c == '>')
            result += '\\';
        result += c == '\n' || c == '\r' ? ' ' : c;
    }
    return result;
}
Value ci_value(Interval ci) {
    auto v = array();
    v.addArrayElement(ci.lower);
    v.addArrayElement(ci.upper);
    return v;
}
bool equal_work(const Plan& p, const Row& a, const Row& b) {
    if (a.worker.output_hash.empty() || b.worker.output_hash.empty())
        return false;
    if (a.worker.output_hash == b.worker.output_hash)
        return true;
    if (p.bit_identical)
        return false;
    return b.worker.equivalent == true && b.worker.null_residual_dbfs &&
           *b.worker.null_residual_dbfs < p.null_dbfs;
}
struct Analysis {
    Metric metric;
    int config = 0;
    detail::Pairs pairs;
    std::optional<Estimate> estimate;
    std::optional<EventEstimate> event;
    double p = 1;
    std::string outcome = "unavailable";
    std::vector<std::string> flags;
};
} // namespace

Report make_report(const Batch& batch) {
    using namespace json_detail;
    try {
        if (auto error = validate_plan(batch.plan))
            return {"", "", 2};
        std::string journal;
        for (const auto& c : batch.chunks) {
            journal += chunk_begin_json(c);
            for (const auto& r : c.rows)
                journal += row_json(c.id, r);
            if (c.status != "interrupted")
                journal += chunk_end_json(c);
        }
        std::string validation_error;
        if (!replay(batch.plan, journal, validation_error))
            return {"", "", 2};
        const auto& plan = batch.plan;
        auto root = object();
        root.setMember("schema", std::string(kReportSchema));
        root.setMember("analysis_version", std::string(kAnalysisVersion));
        root.setMember("plan", parse(plan_json(plan)));
        root.setMember("environment", embedded(plan.environment_json));
        auto controls = array(), chunks = array(), run_evidence = array();
        std::vector<ControlResult> evaluated;
        bool voided = false, incomplete = false, unavailable = false, errored = false;
        int cursor = 0;
        for (const auto& chunk : batch.chunks) {
            auto c = object();
            c.setMember("id", chunk.id);
            c.setMember("status", chunk.status);
            c.setMember("reason", chunk.reason);
            c.setMember("first_pair", chunk.first_pair);
            c.setMember("next_pair", chunk.next_pair);
            chunks.addArrayElement(c);
            if (chunk.status == "complete")
                cursor = chunk.next_pair;
            voided = voided || chunk.status == "void";

            unavailable = unavailable || chunk.status == "unavailable";
            // Worker, release and persistence failures are sealed as "error" chunks
            // (run_chunk exit code 2); the report must not turn them into 0 or 3.
            errored = errored || chunk.status == "error";
            auto checks = evaluate_controls(plan, chunk);
            for (const auto& check : checks) {
                auto v = object();
                v.setMember("chunk", check.chunk);
                v.setMember("config", check.config);
                v.setMember("control", check.control);
                v.setMember("metric", check.metric);
                v.setMember("status", check.status);
                v.setMember("expected", check.expected);
                v.setMember("observed", check.observed);
                controls.addArrayElement(v);
                // Interrupted controls are not blind evidence; completed blind
                // controls invalidate the batch even if a journal says complete.
                if (chunk.status == "complete" && check.status == "blind")
                    voided = true;
                if (chunk.status == "complete" && check.status == "unavailable" &&
                    !optional_startup_metric(check.metric))
                    unavailable = true;
                evaluated.push_back(check);
            }
            for (const auto& row : chunk.rows) {
                auto evidence = parse(row_json(chunk.id, row));
                run_evidence.addArrayElement(evidence);
            }
        }
        const bool finished = cursor == plan.pairs * static_cast<int>(plan.configs.size());
        incomplete = incomplete || !finished;
        root.setMember("chunks", chunks);
        root.setMember("controls", controls);
        root.setMember("runs", run_evidence);
        root.setMember("complete", finished && !voided && !incomplete);
        root.setMember("verdicts_withheld", voided);
        auto fairness = array();
        std::vector<Analysis> analyses;
        std::vector<double> p_values;
        bool unequal = false;
        for (int config = 0; config < static_cast<int>(plan.configs.size()); ++config) {
            for (const auto& metric : metric_catalog(plan.suites)) {
                Analysis a;
                a.metric = metric;
                a.config = config;
                bool calibrated = true;
                for (const auto& chunk : batch.chunks) {
                    if (chunk.status != "complete")
                        continue;
                    auto data = detail::collect(chunk, config, "comparison", metric.id);
                    // A chunk owns only its active configuration.
                    if (chunk.first_pair / plan.pairs != config)
                        continue;
                    a.pairs.missing = a.pairs.missing || data.missing;
                    a.pairs.unavailable = a.pairs.unavailable || data.unavailable;
                    a.pairs.min_calls = std::min(a.pairs.min_calls, data.min_calls);
                    a.pairs.values.insert(a.pairs.values.end(), data.values.begin(),
                                          data.values.end());
                    a.pairs.rows.insert(a.pairs.rows.end(), data.rows.begin(), data.rows.end());
                    for (const auto& check : evaluated) {
                        if (check.chunk != chunk.id || check.config != config ||
                            check.control == "aa")
                            continue;
                        const bool applies =
                            (check.control == "cpu" && metric.suite == "cpu") ||
                            (check.control == "memory" && metric.suite == "memory") ||
                            (check.control == "stall" && metric.suite == "deadline") ||
                            (check.control == "startup-delay" && metric.suite == "startup") ||
                            ((check.control == "editor-delay" || check.control == "occluded") &&
                             metric.suite == "editor");
                        if (applies && check.status != "pass" &&
                            !(optional_startup_metric(check.metric) &&
                              check.status == "unavailable"))
                            calibrated = false;
                    }
                    if (!metric.tail) {
                        const auto control =
                            std::find_if(evaluated.begin(), evaluated.end(), [&](const auto& c) {
                                return c.chunk == chunk.id && c.config == config &&
                                       c.control == "aa" && c.metric == metric.id;
                            });
                        // Fairness-only plans run no A/A controls; no timing verdict is drawn.
                        calibrated = calibrated &&
                                     (plan.fairness_only ||
                                      (control != evaluated.end() && control->status == "pass"));
                    }
                }
                for (auto [left, right] : a.pairs.rows) {
                    if (!equal_work(plan, *left, *right) && metric.suite == "cpu") {
                        unequal = true;
                        if (a.flags.empty())
                            a.flags.emplace_back("unequal work");
                    }
                }
                const bool descriptive =
                    metric.tail && (a.pairs.values.size() < 30 || a.pairs.min_calls < 10'000);
                if (descriptive)
                    a.flags.emplace_back("descriptive-only");
                if (!a.pairs.missing && !a.pairs.unavailable && calibrated &&
                    !a.pairs.values.empty() &&
                    !(detail::onscreen_metric(metric) && !plan.allow_onscreen)) {
                    if (metric.event) {
                        a.event = exact_events(a.pairs.values);
                        if (a.event) {
                            a.p = a.event->p;
                            a.outcome = "inconclusive";
                        }
                    } else {
                        a.estimate =
                            paired_bootstrap(a.pairs.values, plan.seed, metric.lower_is_better);
                        if (a.estimate) {
                            a.p = a.estimate->p;
                            a.outcome = "inconclusive";
                        }
                    }
                }
                // Every planned metric x config belongs to the family, including
                // missing/descriptive ones (p=1). No selection after seeing data.
                p_values.push_back(descriptive || a.outcome == "unavailable" ? 1 : a.p);
                analyses.push_back(std::move(a));
            }
            const Row* left = nullptr;
            const Row* right = nullptr;
            for (const auto& c : batch.chunks)
                if (c.status == "complete")
                    for (const auto& r : c.rows)
                        if (r.accepted && r.request.control == "comparison" &&
                            r.request.config == config) {
                            if (r.request.side == 'A' && !left)
                                left = &r;
                            if (r.request.side == 'B' && !right)
                                right = &r;
                        }
            for (const auto* name :
                 {"bus_layout", "channel_layout", "plugin_type", "sample_rate", "block_size",
                  "latency", "tail", "parameter_count", "state", "content", "signing",
                  "hardened_runtime", "output_equivalence"}) {
                auto item = object();
                item.setMember("config", config);
                item.setMember("item", std::string(name));
                Value a, b;
                if (left && right) {
                    auto fa = embedded(left->worker.fairness_json),
                         fb = embedded(right->worker.fairness_json);
                    if (fa.hasObjectMember(name))
                        a = Value(fa[name]);
                    if (fb.hasObjectMember(name))
                        b = Value(fb[name]);
                }
                std::string status = a.isVoid() || b.isVoid()   ? "unknown"
                                     : compact(a) == compact(b) ? "fair"
                                                                : "differs";
                if (std::string(name) == "output_equivalence") {
                    bool any = false, all = true;
                    for (const auto& a_metric : analyses)
                        if (a_metric.config == config)
                            for (auto [a_row, b_row] : a_metric.pairs.rows) {
                                any = true;
                                all = all && equal_work(plan, *a_row, *b_row);
                            }
                    status = !any ? "unknown" : all ? "fair" : "differs";
                }
                if (std::string(name) != "output_equivalence") {
                    bool observed = false, differs = false, unknown = false;
                    for (const auto& chunk : batch.chunks)
                        if (chunk.status == "complete") {
                            std::map<int, std::pair<const Row*, const Row*>> paired;
                            for (const auto& row : chunk.rows)
                                if (row.accepted && row.request.control == "comparison" &&
                                    row.request.config == config)
                                    (row.request.side == 'A' ? paired[row.request.pair].first
                                                             : paired[row.request.pair].second) =
                                        &row;
                            for (auto [pair, rows] : paired) {
                                (void)pair;
                                observed = true;
                                if (!rows.first || !rows.second) {
                                    unknown = true;
                                    continue;
                                }
                                auto fa = embedded(rows.first->worker.fairness_json),
                                     fb = embedded(rows.second->worker.fairness_json);
                                if (!fa.hasObjectMember(name) || !fb.hasObjectMember(name) ||
                                    fa[name].isVoid() || fb[name].isVoid())
                                    unknown = true;
                                else if (compact(fa[name]) != compact(fb[name]))
                                    differs = true;
                            }
                        }
                    status = differs ? "differs" : !observed || unknown ? "unknown" : "fair";
                }
                item.setMember("status", status);
                item.setMember("a", a);
                item.setMember("b", b);
                fairness.addArrayElement(item);
            }
        }
        std::stable_sort(analyses.begin(), analyses.end(), [](const auto& a, const auto& b) {
            return a.metric.suite < b.metric.suite;
        });
        p_values.clear();
        for (const auto& a : analyses) {
            const bool descriptive =
                std::find(a.flags.begin(), a.flags.end(), "descriptive-only") != a.flags.end();
            p_values.push_back(descriptive || a.outcome == "unavailable" ? 1 : a.p);
        }
        const auto corrected = holm_adjust(p_values);
        auto metrics = array(), events = array(), memory = array();
        std::ostringstream markdown;
        markdown.imbue(std::locale::classic());
        markdown << std::setprecision(10);
        markdown << "# Plugin A/B benchmark\n\nA: " << md(plan.label_a)
                 << "\n\nB: " << md(plan.label_b) << "\n\n";
        if (unequal)
            markdown << "**Unequal work:** CPU comparisons include non-equivalent or unverified "
                        "output. Use `pulp audio compare` to investigate sound differences.\n\n";
        markdown << "Fairness differences and unknowns:\n\n";
        for (auto item : fairness)
            if (text(item["status"]) != "fair")
                markdown << "- Config " << small_int(item["config"]) << " / " << text(item["item"])
                         << ": " << text(item["status"]) << "\n";
        markdown << "\nControls:\n\n";
        for (const auto& c : evaluated)
            markdown << "- Chunk " << c.chunk << " / config " << c.config << " / " << c.control
                     << " / " << c.metric << ": " << c.status << "; expected " << md(c.expected)
                     << "; observed " << md(c.observed) << "\n";
        if (voided)
            markdown << "\n**VOID: a gate or control failed. Verdict tables withheld.**\n";
        else if (incomplete)
            markdown << "\nIncomplete batch; resume before drawing a conclusion.\n";
        std::string suite;
        for (std::size_t i = 0; i < analyses.size(); ++i) {
            auto& a = analyses[i];
            // Controls-only and fairness-only reports carry no comparison verdicts, so
            // comparison unavailability must not force exit 3 for them.
            if (a.outcome == "unavailable" && !optional_startup_metric(a.metric.id) &&
                !plan.controls_only && !plan.fairness_only)
                unavailable = true;
            if (a.estimate && !incomplete && !voided &&
                std::find(a.flags.begin(), a.flags.end(), "descriptive-only") == a.flags.end())
                a.outcome = verdict(*a.estimate, corrected[i], plan.margin);
            // Failure to reject an event difference is not equivalence.
            if (a.event && !incomplete && !voided && corrected[i] < .05)
                a.outcome = a.event->b_events > a.event->a_events ? "worse" : "better";
            if (voided)
                a.outcome = "withheld";
            auto v = object();
            v.setMember("metric", a.metric.id);
            v.setMember("suite", a.metric.suite);
            v.setMember("unit", a.metric.unit);
            v.setMember("config", a.config);
            v.setMember("n", static_cast<std::int64_t>(a.pairs.values.size()));
            v.setMember("a_median", a.estimate ? Value(a.estimate->a_median) : Value{});
            v.setMember("b_median", a.estimate ? Value(a.estimate->b_median) : Value{});
            v.setMember("ratio", a.estimate ? Value(a.estimate->ratio) : Value{});
            v.setMember("ci", a.estimate ? ci_value(a.estimate->ci) : Value{});
            v.setMember("holm_p", corrected[i]);
            v.setMember("verdict", a.outcome);
            v.setMember("min_calls_per_run",
                        a.pairs.min_calls == UINT64_MAX
                            ? Value{}
                            : Value(static_cast<std::int64_t>(a.pairs.min_calls)));
            auto flags = array();
            for (const auto& flag : a.flags)
                flags.addArrayElement(flag);
            v.setMember("flags", flags);
            metrics.addArrayElement(v);
            if (a.event) {
                auto e = object();
                e.setMember("metric", a.metric.id);
                e.setMember("config", a.config);
                e.setMember("n", static_cast<std::int64_t>(a.event->n));
                e.setMember("a_runs_with_event", static_cast<std::int64_t>(a.event->a_events));
                e.setMember("b_runs_with_event", static_cast<std::int64_t>(a.event->b_events));
                e.setMember("exact_p", a.event->p);
                e.setMember("holm_p", corrected[i]);
                events.addArrayElement(e);
            }
            if (!voided && !plan.controls_only && !plan.fairness_only) {
                if (suite != a.metric.suite) {
                    suite = a.metric.suite;
                    markdown << "\n## " << suite
                             << "\n\n| Metric | Config | n | A | B | Ratio | 95% CI | Holm p | "
                                "Verdict | Flags |\n"
                             << "|---|---|---:|---:|---:|---:|---|---:|---|---|\n";
                }
                markdown << "| " << a.metric.id << " | " << a.config << " | "
                         << a.pairs.values.size() << " | ";
                if (a.estimate)
                    markdown << a.estimate->a_median << " | " << a.estimate->b_median << " | "
                             << a.estimate->ratio << " | " << a.estimate->ci.lower << " .. "
                             << a.estimate->ci.upper;
                else if (a.event)
                    markdown << a.event->a_events << "/" << a.event->n << " | " << a.event->b_events
                             << "/" << a.event->n << " | — | —";
                else
                    markdown << "unavailable | unavailable | — | —";
                markdown << " | " << corrected[i] << " | " << a.outcome << " | ";
                for (const auto& f : a.flags)
                    markdown << f << "; ";
                markdown << "|\n";
            }
        }
        for (const auto& chunk : batch.chunks)
            if (chunk.status == "complete")
                for (const auto& row : chunk.rows)
                    if (row.accepted && row.request.control == "comparison") {
                        auto item = object();
                        item.setMember("config", row.request.config);
                        item.setMember("pair", row.request.pair);
                        item.setMember("side", std::string(1, row.request.side));
                        item.setMember("series", embedded(row.worker.memory_json, true));
                        auto summaries = array();
                        std::string memory_error;
                        auto points = parse_memory_series(row.worker.memory_json, memory_error);
                        auto summary = points ? summarize_memory(*points) : std::nullopt;
                        for (const auto& id : {"memory.peak", "memory.settled",
                                               "memory.settle_time", "memory.released"}) {
                            auto v = object();
                            v.setMember("metric", std::string(id));
                            std::optional<double> value;
                            if (summary) {
                                const std::string name = id;
                                value = name == "memory.peak"          ? summary->peak
                                        : name == "memory.settled"     ? summary->settled
                                        : name == "memory.settle_time" ? summary->settle_time_ms
                                                                       : summary->released;
                            }
                            v.setMember("value", nullable(value));
                            summaries.addArrayElement(v);
                        }
                        item.setMember("summaries", summaries);
                        memory.addArrayElement(item);
                    }
        root.setMember("fairness", fairness);
        root.setMember("metrics",
                       voided || plan.controls_only || plan.fairness_only ? array() : metrics);
        root.setMember("events",
                       voided || plan.controls_only || plan.fairness_only ? array() : events);
        root.setMember("memory", memory);
        const int exit_code = voided ? 1 : errored ? 2 : unavailable ? 3 : 0;
        root.setMember("exit_code", exit_code);
        markdown
            << "\nSame means the entire interval is within the margin, not identity. Results apply "
               "only to this machine, gate, stimulus, state and configuration. Render-thread "
               "timing excludes plugin worker threads; process CPU excludes GPU work. Tails "
               "require 30 pairs and 10000 calls per run on each side for a verdict.\n";
        return {dump(root), markdown.str(), exit_code};
    } catch (const std::exception&) {
        return {"", "", 2};
    }
}
} // namespace pulp::bench
