// Opens a link through xdg-open, the desktop's own launcher.

#include "../../src/dialog_internal.hpp"

#include <pulp/platform/child_process.hpp>

namespace pulp::platform::detail {

bool native_open_url(const std::string& url) {
    // A host such as Ardour points LD_LIBRARY_PATH at the libraries it bundles,
    // and a browser that loads those dies at start, so the child does not get
    // it. Without a desktop session xdg-open runs the browser itself and
    // returns when the user quits it, so it goes to the background. The URL is
    // an argument, never part of the script.
    static const char* const script = "unset LD_LIBRARY_PATH\n"
                                      "command -v xdg-open >/dev/null 2>&1 || exit 127\n"
                                      "xdg-open \"$1\" </dev/null >/dev/null 2>&1 &\n";
    ProcessOptions options;
    options.timeout_ms = 5000;
    options.capture_stdout = false;
    options.capture_stderr = false;
    const ProcessResult result = ChildProcess::run("/bin/sh", {"-c", script, "sh", url}, options);
    return result.exit_code == 0 && !result.timed_out;
}

} // namespace pulp::platform::detail
