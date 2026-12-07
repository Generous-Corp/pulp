#include "cmd_bench.hpp"
#include "cli_common.hpp"
#include "cmd_audio_plugin_common.hpp"
#include "design_file_io.hpp"
#include <algorithm>
#include <choc/text/choc_JSON.h>
#include <chrono>
#include <fstream>
#include <iostream>
#include <pulp/bench/worker.hpp>
#include <pulp/runtime/crypto.hpp>
#include <set>
#include <system_error>

namespace {
namespace bench = pulp::bench;
namespace lab = pulp::cli::plugin_lab;
namespace io = pulp::cli::design;
using Value = choc::value::Value;

int fail(const std::string& reason, int code = 2) {
    std::cerr << "pulp bench: " << reason << '\n';
    return code;
}
void usage() {
    std::cout
        << "pulp bench ab|fairness|report|env|controls\n\n"
           "  ab --a <bundle> --b <bundle> [--format au|vst3|clap]\n"
           "     [--suite cpu,deadline,startup,editor,memory,idle,instances,state,scan,latency]\n"
           "     [--pairs 30] [--rates 44100,48000,96000] [--blocks 64,128,512]\n"
           "     [--stimulus file.json] [--state-a file] [--state-b file] [--content-manifest "
           "file]\n"
           "     [--gate-profile file] [--gate-cmd executable] [--margin 0.05]\n"
           "     [--chunk-minutes 120] [--max-attempts 3] [--worker-timeout-ms 60000]\n"
           "     [--allow-onscreen] [--deep] [--bit-identical] [--label-a name] [--label-b name]\n"
           "     [--out directory] [--json]\n"
           "  ab --resume directory [--json]    Continue the immutable plan, one chunk\n"
           "  fairness --a bundle --b bundle [options]   Equal-work checks without timing\n"
           "  controls --a fixture-bundle [options]      Instrument self-test only\n"
           "  report directory [--json]                 Deterministic re-analysis\n"
           "  env [--json]                              Environment and quiet gate\n\n"
           "Exit: 0 report produced, 1 void, 2 bad input/worker missing, 3 instrument "
           "unavailable.\n"
           "Platform worker suites are unavailable in this build. No plugin verdict is "
           "fabricated.\n";
}
std::optional<std::string> read(const fs::path& p) {
    std::error_code ec;
    if (fs::is_symlink(p, ec) || ec || !fs::is_regular_file(p, ec) || ec ||
        fs::file_size(p, ec) > 512ULL * 1024 * 1024 || ec)
        return {};
    std::string s;
    if (!io::read_text_file_checked(p, s))
        return {};
    return s;
}
std::optional<std::string> hash_path(const fs::path& path) {
    std::error_code ec;
    // Bundle-internal symlinks are allowed only when they resolve inside the
    // bundle; hash the resolved bytes and link spelling, never an outside tree.
    const auto root = fs::canonical(path, ec);
    if (ec)
        return {};
    if (fs::is_regular_file(root, ec))
        return pulp::runtime::sha256_file_hex(root, 8ULL * 1024 * 1024 * 1024);
    if (!fs::is_directory(root, ec) || ec)
        return {};
    std::vector<fs::path> members;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        members.push_back(it->path());
    if (ec)
        return {};
    std::sort(members.begin(), members.end());
    std::string digest_input;
    for (const auto& member : members) {
        const auto resolved = fs::canonical(member, ec);
        if (ec)
            return {};
        auto rel = resolved.lexically_relative(root);
        if (rel.empty() || *rel.begin() == "..")
            return {};
        auto name = member.lexically_relative(root).generic_string();
        digest_input += std::to_string(name.size()) + ":" + name;
        if (fs::is_symlink(member, ec))
            digest_input += "link:" + fs::read_symlink(member, ec).generic_string() + "\n";
        if (fs::is_regular_file(member, ec)) {
            auto hash = pulp::runtime::sha256_file_hex(member, 8ULL * 1024 * 1024 * 1024);
            if (!hash)
                return {};
            digest_input += "file:" + *hash;
        } else if (!fs::is_directory(member, ec))
            return {};
        if (ec)
            return {};
        digest_input += '\n';
    }
    return pulp::runtime::sha256_hex(digest_input);
}
std::optional<std::string> identities(const bench::Plan& p) {
    auto v = choc::value::createObject("");
    for (const auto& [key, path] : std::vector<std::pair<std::string, std::string>>{
             {"a", p.a},
             {"b", p.b},
             {"stimulus", p.stimulus},
             {"state_a", p.state_a},
             {"state_b", p.state_b},
             {"content_manifest", p.content_manifest},
             {"worker", current_executable_path().string()}}) {
        if (path.empty()) {
            v.setMember(key, Value{});
            continue;
        }
        auto hash = hash_path(path);
        if (!hash)
            return {};
        v.setMember(key, *hash);
    }
    if (!p.content_manifest.empty()) {
        auto data = read(p.content_manifest);
        if (!data)
            return {};
        auto wrapped = choc::json::parse("[" + *data + "]");
        if (wrapped.size() != 1 || !wrapped[0].isObject() || !wrapped[0].hasObjectMember("files"))
            return {};
        auto files = wrapped[0]["files"];
        if (!files.isArray() || files.size() > 4096)
            return {};
        auto content = choc::value::createObject("");
        std::set<std::string> seen;
        for (auto file : files) {
            if (!file.isObject() || !file.hasObjectMember("path") || !file["path"].isString() ||
                !file.hasObjectMember("sha256") || !file["sha256"].isString())
                return {};
            const std::string name(file["path"].getString()), expected(file["sha256"].getString());
            if (name.empty() || !seen.insert(name).second || expected.size() != 64 ||
                expected.find_first_not_of("0123456789abcdef") != std::string::npos)
                return {};
            fs::path path(name);
            if (path.is_relative())
                path = fs::path(p.content_manifest).parent_path() / path;
            auto hash = hash_path(path);
            if (!hash || *hash != expected)
                return {};
            content.setMember(name, *hash);
        }
        v.setMember("content_files", content);
    }
    return choc::json::toString(v, false);
}
class DirectoryLock {
  public:
    explicit DirectoryLock(fs::path root) : path_(std::move(root) / ".writer-lock") {
        std::error_code ec;
        owned_ = fs::create_directory(path_, ec) && !ec;
    }
    ~DirectoryLock() {
        if (owned_) {
            std::error_code ec;
            fs::remove(path_, ec);
        }
    }
    bool owned() const {
        return owned_;
    }

  private:
    fs::path path_;
    bool owned_ = false;
};
std::optional<bench::Batch> load_batch(const fs::path& dir, std::string& error) {
    auto plan_data = read(dir / "plan.json"), rows = read(dir / "rows.jsonl");
    if (!plan_data || !rows) {
        error = "cannot read plan.json and rows.jsonl";
        return {};
    }
    auto plan = bench::parse_plan(*plan_data, error);
    if (!plan)
        return {};
    return bench::replay(*plan, *rows, error);
}
int write_report(const fs::path& dir, const bench::Batch& batch, bool json) {
    auto report = bench::make_report(batch);
    if (report.json.empty())
        return fail("report analysis failed");
    if (!io::write_text_file_atomic(dir / "report.json", report.json) ||
        !io::write_text_file_atomic(dir / "report.md", report.markdown))
        return fail("cannot publish report");
    std::cout << (json ? report.json : report.markdown);
    return report.exit_code;
}
} // namespace

int cmd_bench(const std::vector<std::string>& args) {
    try {
        if (!args.empty() && args[0] == "__worker") {
            if (args.size() != 5 || args[1] != "--request" || args[3] != "--result")
                return fail("invalid worker protocol");
            auto input = read(args[2]);
            if (!input)
                return fail("cannot read worker request");
            const auto result = bench::execute_worker(*input);
            if (!io::write_text_file_atomic(args[4], bench::worker_json(result)))
                return fail("cannot write worker result");
            return result.exit_code;
        }
        std::string error;
        auto options = pulp::cli::parse_bench_args(args, error);
        if (!options)
            return fail(error);
        if (options->help) {
            usage();
            return 0;
        }
        if (options->command == "env") {
            auto v = choc::json::parse(bench::capture_environment());
            const auto gate = bench::capture_gate(fs::current_path());
            v.setMember("gate", choc::json::parse(bench::gate_json(gate)));
            auto failures = choc::value::createEmptyArray();
            for (const auto& reason : bench::gate_failures({}, gate))
                failures.addArrayElement(reason);
            v.setMember("gate_failures", failures);
            v.setMember("gate_passed", failures.size() == 0);
            v.setMember("cli_version", std::string(PULP_SDK_VERSION));
            auto hash = hash_path(current_executable_path());
            v.setMember("worker_binary_hash", hash ? Value(*hash) : Value{});
            if (options->json)
                std::cout << choc::json::toString(v, true) << '\n';
            else
                std::cout << "Environment probes unavailable; quiet gate failed closed.\n"
                          << choc::json::toString(v, true) << '\n';
            return 3;
        }
        const fs::path dir = fs::absolute(options->output);
        std::error_code ec;
        if (fs::is_symlink(dir, ec))
            return fail("output directory must not be a symlink");
        if (options->command == "report") {
            DirectoryLock lock(dir);
            if (!lock.owned())
                return fail("report directory busy or missing");
            auto batch = load_batch(dir, error);
            if (!batch)
                return fail(error);
            return write_report(dir, *batch, options->json);
        }
        bench::Batch batch;
        if (!options->resume.empty()) {
            auto saved = load_batch(dir, error);
            if (!saved)
                return fail(error);
            batch = std::move(*saved);
            const auto command = batch.plan.controls_only   ? "controls"
                                 : batch.plan.fairness_only ? "fairness"
                                                            : "ab";
            if (options->command != command)
                return fail("resume command differs from stored plan");
        } else {
            batch.plan = options->plan;
            auto& p = batch.plan;
            for (auto* path :
                 {&p.a, &p.b, &p.stimulus, &p.state_a, &p.state_b, &p.content_manifest})
                if (!path->empty())
                    *path = fs::absolute(*path).string();
            if (p.label_a.empty())
                p.label_a = fs::path(p.a).filename().string();
            if (p.label_b.empty())
                p.label_b = fs::path(p.b).filename().string();
            if (!options->gate_profile.empty()) {
                auto data = read(options->gate_profile);
                if (!data)
                    return fail("cannot read gate profile");
                auto profile = bench::parse_gate_profile(*data, error);
                if (!profile)
                    return fail(error);
                p.gate = *profile;
            }
            auto hashes = identities(p);
            if (!hashes)
                return fail("cannot hash input bundle, state, stimulus or content manifest");
            auto environment = choc::json::parse(bench::capture_environment());
            environment.setMember("input_hashes", choc::json::parse(*hashes));
            environment.setMember("cli_version", std::string(PULP_SDK_VERSION));
            p.environment_json = choc::json::toString(environment, false);
        }
        // The same path remains wired when a platform worker replaces the stub.
        if (!bench::worker_available())
            return fail("worker missing: platform benchmark suites are unavailable");
        if (options->resume.empty()) {
            if (fs::exists(dir, ec))
                return fail("output already exists; use --resume or a new directory");
            if (!fs::create_directories(dir, ec) || ec)
                return fail("cannot create output directory");
        }
        DirectoryLock lock(dir);
        if (!lock.owned())
            return fail("batch has another writer; inspect .writer-lock");
        // Re-read under exclusive custody so two resume invocations cannot share a cursor.
        if (!options->resume.empty()) {
            auto saved = load_batch(dir, error);
            if (!saved)
                return fail(error);
            batch = std::move(*saved);
        }
        const auto hashes = identities(batch.plan);
        auto environment = choc::json::parse(batch.plan.environment_json);
        if (!hashes || !environment.hasObjectMember("input_hashes") ||
            choc::json::toString(environment["input_hashes"], false) != *hashes)
            return fail("resume input or worker hash changed");
        if (options->resume.empty()) {
            if (!io::write_text_file_atomic(dir / "plan.json", bench::plan_json(batch.plan)) ||
                !io::write_text_file_atomic(dir / "rows.jsonl", ""))
                return fail("cannot initialize batch");
        }
        for (const auto* name : {"plan.json", "rows.jsonl", "report.json", "report.md"})
            if (fs::is_symlink(dir / name, ec))
                return fail("batch files must not be symlinks");
        std::ofstream journal(dir / "rows.jsonl", std::ios::binary | std::ios::app);
        if (!journal)
            return fail("cannot append journal");
        std::string lease;
        bench::Hooks hooks;
        hooks.acquire = [&] {
            if (batch.plan.gate_command.empty())
                return true;
            auto result =
                pulp::platform::exec(batch.plan.gate_command,
                                     {"acquire", std::to_string(batch.plan.chunk_minutes)}, 5000);
            if (result.exit_code != 0 || result.timed_out || result.output_limit_exceeded)
                return false;
            lease = result.stdout_output;
            while (!lease.empty() && (lease.back() == '\n' || lease.back() == '\r'))
                lease.pop_back();
            return !lease.empty() && lease.size() <= 4096;
        };
        hooks.release = [&] {
            if (batch.plan.gate_command.empty())
                return true;
            auto result = pulp::platform::exec(batch.plan.gate_command, {"release", lease}, 5000);
            return result.exit_code == 0 && !result.timed_out;
        };
        hooks.gate = [&] { return bench::capture_gate(dir); };
        hooks.monotonic_ms = [] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        };
        hooks.append = [&](const std::string& line) {
            journal << line;
            journal.flush();
            return journal.good();
        };
        hooks.worker = [&](const bench::Plan& plan, const bench::Request& request) {
            bench::WorkerResult result;
            auto current_hashes = identities(plan);
            if (!current_hashes || *current_hashes != *hashes) {
                result.reason = "input identity changed during batch";
                return result;
            }
            auto temp = lab::PrivateTempDirectory::create("pulp-bench");
            if (!temp) {
                result.reason = "cannot create private worker directory";
                return result;
            }
            const auto input = temp->path() / "request.json", output = temp->path() / "result.json";
            if (!io::write_text_file_atomic(input, bench::request_json(plan, request))) {
                result.reason = "cannot write request";
                return result;
            }
            auto process = lab::run_disposable_worker(
                {"bench", "__worker", "--request", input.string(), "--result", output.string()},
                request.timeout_ms);
            if (process.timed_out || process.exit_code < 0) {
                result.reason = "worker crashed or timed out; no measurement admitted";
                return result;
            }
            auto raw = read(output);
            if (!raw) {
                result.reason = "worker produced no result";
                return result;
            }
            std::string problem;
            auto parsed = bench::parse_worker(*raw, problem);
            if (!parsed || parsed->exit_code != process.exit_code) {
                result.reason = "invalid worker result: " + problem;
                return result;
            }
            current_hashes = identities(plan);
            if (!current_hashes || *current_hashes != *hashes) {
                result.reason = "input identity changed during worker run";
                return result;
            }
            return *parsed;
        };
        const auto result = bench::run_chunk(batch, hooks);
        journal.close();
        auto recorded = load_batch(dir, error);
        if (!recorded)
            return fail(error);
        const int report_code = write_report(dir, *recorded, options->json);
        if (result.exit_code != 0)
            return fail(result.reason, result.exit_code);
        return report_code;
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}
