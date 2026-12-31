#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <unistd.h>
#endif

namespace pulp::test {

// CTest has no per-test way out of `--repeat until-pass`, and a case that can
// end "not tested" would let the second try replace a failure with a skip. A
// try marks itself in a file named for the ctest process running it and clears
// the mark only when it passes or is not tested; a try that finds the mark
// fails. Run any other way than by ctest, or off Apple platforms, there is no
// mark.
class RetryLatch {
  public:
    explicit RetryLatch(const std::string& name) {
#if defined(__APPLE__)
        int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getppid()};
        kinfo_proc parent{};
        std::size_t size = sizeof(parent);
        if (sysctl(mib, 4, &parent, &size, nullptr, 0) != 0 || size == 0 ||
            std::string(parent.kp_proc.p_comm) != "ctest")
            return;
        // The start time keeps a reused process id from matching an old mark.
        const auto start = parent.kp_proc.p_starttime;
        path_ = std::filesystem::temp_directory_path() /
                ("pulp-" + name + "-" + std::to_string(getppid()) + "-" +
                 std::to_string(start.tv_sec) + "." + std::to_string(start.tv_usec));
#else
        (void)name;
#endif
    }

    bool earlier_try_failed() const {
        return !path_.empty() && std::filesystem::exists(path_);
    }

    std::string earlier_numbers() const {
        std::ifstream in(path_);
        std::string line;
        std::getline(in, line);
        return line;
    }

    // False when the mark should have been written and was not.
    bool mark(const std::string& numbers) const {
        if (path_.empty())
            return true;
        std::ofstream out(path_, std::ios::trunc);
        out << numbers << '\n';
        return out.good();
    }

    void clear() const {
        std::error_code ignored;
        if (!path_.empty())
            std::filesystem::remove(path_, ignored);
    }

  private:
    std::filesystem::path path_;
};

} // namespace pulp::test
