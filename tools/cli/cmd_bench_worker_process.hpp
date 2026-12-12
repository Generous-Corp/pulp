#pragma once

#include <string>
#include <vector>

namespace pulp::cli {

// Result of one disposable worker launch. `reason` is non-empty when the
// launch could not produce a result file; `output` holds the worker's result
// text otherwise.
struct DisposableWorkerRun {
    bool timed_out = false;
    int exit_code = -1;
    std::string reason;
    std::string output;
};

// Writes `request_text` into a private temporary directory, runs this binary
// with `args` plus `--request <file> --result <file>` appended, and reads the
// result file back. Lives in a separate translation unit so callers do not
// need the plugin-host headers.
DisposableWorkerRun run_disposable_worker_exchange(const std::string& temp_prefix,
                                                   const std::vector<std::string>& args,
                                                   const std::string& request_text, int timeout_ms);

} // namespace pulp::cli
