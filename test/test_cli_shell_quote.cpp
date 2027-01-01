// pulp #776 — pin the shell_quote contract.
//
// Until 2026-04-26, `shell_quote` Unix-style escaped backslashes
// unconditionally. On Windows that broke `git clone "C:\path"
// dest`: the URL written into `dest/.git/config` had doubled
// backslashes, so the next `git fetch origin` couldn't resolve the
// remote and `bump_one`'s origin/main redundancy gate silently
// fell through, returning "bumped" where the test expected "skipped".
//
// These tests assert the platform-correct shapes so the algorithm
// can't silently regress to the broken pre-#776 form. POSIX side
// keeps the original escape-`\`-and-`"` contract; Windows side
// follows the canonical MSVCRT argv-parsing rules from Microsoft's
// docs.

#include <catch2/catch_test_macros.hpp>

#include "support/unique_temp_dir.hpp"

#include "../tools/cli/cli_common.hpp"
#include "../tools/cli/cli_doctor.hpp"

#include <pulp/runtime/system.hpp>

#include <cctype>
#include <filesystem>
#include <fstream>
#include <limits>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

TEST_CASE("yaml_value reads plain and list-item scalars", "[cli][yaml][docs][issue-643]") {
    REQUIRE(yaml_value("slug: getting-started", "slug") == "getting-started");
    REQUIRE(yaml_value("  - slug: getting-started", "slug") == "getting-started");
    REQUIRE(yaml_value("      - name: ship", "name") == "ship");
    REQUIRE(yaml_value("      summary: Sign and package", "summary") == "Sign and package");
    REQUIRE(yaml_value("      - summary: list item", "summary") == "list item");
}

TEST_CASE("yaml_value rejects mismatched keys and empty values", "[cli][yaml]") {
    REQUIRE(yaml_value("slug_name: wrong", "slug").empty());
    REQUIRE(yaml_value("slug", "slug").empty());
    REQUIRE(yaml_value("slug:", "slug").empty());
    REQUIRE(yaml_value("  - slug:", "slug").empty());
    REQUIRE(yaml_value("name: ship", "slug").empty());
    REQUIRE(yaml_value("  - name: ship", "slug").empty());
}

TEST_CASE("cli string helpers preserve command-facing contracts", "[cli][common]") {
    REQUIRE(trim("  \tPulp\n") == "Pulp");
    REQUIRE(strip_quotes("\"quoted value\"") == "quoted value");
    REQUIRE(strip_quotes("'quoted value'") == "quoted value");
    REQUIRE(strip_quotes("\"unterminated") == "\"unterminated");
    REQUIRE(replace_all_str("one two one", "one", "three") == "three two three");
    REQUIRE(icontains("Audio Plugin Framework", "plugin"));
    REQUIRE(icontains("Audio Plugin Framework", "PLUGIN"));
    REQUIRE_FALSE(icontains("Audio Plugin Framework", "video"));
    REQUIRE(icontains("Audio Plugin Framework", ""));
    REQUIRE(sanitize_process_output(std::string("ok\0hidden\n", 10)) == "okhidden\n");
    REQUIRE(truncate_message("short", 10) == "short");
    REQUIRE(truncate_message("abcdef", 3) == "abc...");
}

TEST_CASE("parse_size_arg accepts decimal integers without disturbing failures",
          "[cli][common]") {
    std::size_t value = 77;
    REQUIRE(parse_size_arg("0", "--top", value));
    REQUIRE(value == 0);
    REQUIRE(parse_size_arg("42", "--top", value));
    REQUIRE(value == 42);
    REQUIRE(parse_size_arg(std::to_string(std::numeric_limits<std::size_t>::max()),
                           "--top",
                           value));
    REQUIRE(value == std::numeric_limits<std::size_t>::max());

    value = 1234;
    REQUIRE_FALSE(parse_size_arg("", "--top", value));
    REQUIRE(value == 1234);
    REQUIRE_FALSE(parse_size_arg("-1", "--top", value));
    REQUIRE(value == 1234);
    REQUIRE(parse_size_arg("+1", "--top", value));
    REQUIRE(value == 1);
    value = 1234;
    REQUIRE_FALSE(parse_size_arg("10x", "--top", value));
    REQUIRE(value == 1234);
    REQUIRE_FALSE(parse_size_arg("1.5", "--top", value));
    REQUIRE(value == 1234);
}

TEST_CASE("parse_double_arg accepts finite decimals and rejects non-finite text",
          "[cli][common]") {
    double value = 9.0;
    REQUIRE(parse_double_arg("0", "--min-score", value));
    REQUIRE(value == 0.0);
    REQUIRE(parse_double_arg("0.75", "--min-score", value));
    REQUIRE(value == 0.75);
    REQUIRE(parse_double_arg("-2.5", "--min-score", value));
    REQUIRE(value == -2.5);

    value = 4.25;
    REQUIRE_FALSE(parse_double_arg("", "--min-score", value));
    REQUIRE(value == 4.25);
    REQUIRE_FALSE(parse_double_arg("nan", "--min-score", value));
    REQUIRE(value == 4.25);
    REQUIRE_FALSE(parse_double_arg("NaNx", "--min-score", value));
    REQUIRE(value == 4.25);
    REQUIRE_FALSE(parse_double_arg("inf", "--min-score", value));
    REQUIRE(value == 4.25);
    REQUIRE_FALSE(parse_double_arg("0.5x", "--min-score", value));
    REQUIRE(value == 4.25);
}

static bool visual_studio_probe_has_workload(const std::string& version) {
    return !version.empty();
}

TEST_CASE("Visual Studio integration requires a matching workload", "[cli][doctor]") {
    CHECK_FALSE(visual_studio_probe_has_workload(""));
    CHECK(visual_studio_probe_has_workload("18.0.10000.0"));
}

TEST_CASE("Windows doctor ignores shell errors when cl is missing", "[cli][doctor]") {
    const auto missing = windows_compiler_check(false, "cl is not recognized", "");
    CHECK_FALSE(missing.passed);
    CHECK(missing.detail.empty());
    CHECK_FALSE(missing.fix.empty());

    const auto build_tools = windows_compiler_check(false, "cl is not recognized", "Build Tools");
    CHECK(build_tools.passed);
    CHECK(build_tools.detail.find("Build Tools") != std::string::npos);
    CHECK(build_tools.detail.find("not recognized") == std::string::npos);

    const auto compiler = windows_compiler_check(true, "Microsoft C++", "Build Tools");
    CHECK(compiler.passed);
    CHECK(compiler.detail == "Microsoft C++");
    CHECK_FALSE(windows_compiler_check(true, "", "").passed);
}

TEST_CASE("Visual Studio query includes Build Tools installations", "[cli][doctor]") {
    CHECK(visual_studio_query("displayName").find(" -products * ") != std::string::npos);
}

#ifdef _WIN32

TEST_CASE("shell_quote leaves Windows path backslashes literal", "[cli][shell-quote][issue-776]") {
    REQUIRE(shell_quote(std::string("C:\\Users\\foo")) == "\"C:\\Users\\foo\"");
}

TEST_CASE("shell_quote handles Windows paths with spaces", "[cli][shell-quote][issue-776]") {
    REQUIRE(shell_quote(std::string("C:\\Program Files\\git\\cmd")) ==
            "\"C:\\Program Files\\git\\cmd\"");
}

TEST_CASE("shell_quote escapes embedded quote per MSVCRT rules", "[cli][shell-quote][issue-776]") {
    // A literal " inside the argument needs one extra backslash so the
    // parser doesn't end the quoted region. Existing backslashes in the
    // run before the " are NOT doubled when there are none.
    //
    // Input:  say "hi"
    // Output: "say \"hi\""
    REQUIRE(shell_quote(std::string("say \"hi\"")) == "\"say \\\"hi\\\"\"");
}

TEST_CASE("shell_quote doubles backslashes that immediately precede an embedded quote",
          "[cli][shell-quote][issue-776]") {
    // For a run of N backslashes followed by ", the algorithm emits
    // (2N + 1) backslashes then the quote.
    //
    // Input:  foo\\"bar     (chars: f o o \ \ " b a r)
    // Output: "foo\\\\\\"bar"   (chars: " f o o \ \ \ \ \ " b a r ")
    REQUIRE(shell_quote(std::string("foo\\\\\"bar")) == "\"foo\\\\\\\\\\\"bar\"");
}

TEST_CASE("shell_quote doubles trailing backslashes so they don't escape the closing quote",
          "[cli][shell-quote][issue-776]") {
    // Input:  C:\foo\        (chars: C : \ f o o \)
    // Output: "C:\foo\\"     (the trailing run is doubled to 2 backslashes
    //                        before the closing ")
    REQUIRE(shell_quote(std::string("C:\\foo\\")) == "\"C:\\foo\\\\\"");
}

TEST_CASE("shell_quote leaves cmd.exe metacharacters inert inside quotes",
          "[cli][shell-quote][issue-776]") {
    // `&`, `|`, `<`, `>`, `%`, `!`, `^` are inert inside `"..."` to
    // cmd.exe — wrapping is enough; we don't need to ^-escape them.
    REQUIRE(shell_quote(std::string("a&b|c<d>e")) == "\"a&b|c<d>e\"");
}

TEST_CASE("exec_output runs a quoted program with a redirect", "[cli][shell-quote]") {
    // The special characters make cmd.exe drop the outer quotes, so without
    // shell_command_line this runs a program named after the text up to the
    // first space and gives no output.
    const pulp::test::ScopedTempDir dir{"pulp quoted (program)"};
    const auto script = dir.path / "say.cmd";
    std::ofstream output(script);
    output << "@echo [%~1] [%~2]\n";
    output.close();
    REQUIRE(output.good());
    CHECK(exec_output(shell_quote(script) + " \"one two\" three 2>nul") == "[one two] [three]");
    CHECK(exec_output(shell_quote(script) + " \"one two\" \"three\"") == "[one two] [three]");
    CHECK(exec_output(shell_quote(script)) == "[] []");
    CHECK(exec_output("echo plain 2>nul").rfind("plain", 0) == 0);
}

TEST_CASE("the doctor's Visual Studio query answers", "[cli][shell-quote][doctor]") {
    const auto root = pulp::runtime::get_env("ProgramFiles(x86)").value_or("");
    const auto executable =
        std::filesystem::path(root) / "Microsoft Visual Studio/Installer/vswhere.exe";
    if (!std::filesystem::exists(executable))
        SKIP("no Visual Studio installer on this machine");

    // Probe without cmd.exe so a quoting regression in exec_output cannot
    // masquerade as a machine without a C++ workload.
    const pulp::test::ScopedTempDir dir{"pulp vswhere probe"};
    const auto output_path = dir.path / "version.txt";
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    const HANDLE output =
        CreateFileW(output_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &attributes, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(output != INVALID_HANDLE_VALUE);
    const HANDLE input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     &attributes, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (input == INVALID_HANDLE_VALUE)
        CloseHandle(output);
    REQUIRE(input != INVALID_HANDLE_VALUE);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = output;
    startup.hStdError = output;
    startup.hStdInput = input;
    PROCESS_INFORMATION process{};
    auto command = L"\"" + executable.wstring() +
                   L"\" -latest -products * -requiresAny"
                   L" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64"
                   L" -requires Microsoft.VisualStudio.Component.VC.Tools.ARM64"
                   L" -property installationVersion";
    const bool started =
        CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                       nullptr, nullptr, &startup, &process) != 0;
    CloseHandle(output);
    CloseHandle(input);
    REQUIRE(started);
    CloseHandle(process.hThread);
    const auto waited = WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 1;
    const bool got_exit_code = GetExitCodeProcess(process.hProcess, &exit_code) != 0;
    CloseHandle(process.hProcess);
    REQUIRE(waited == WAIT_OBJECT_0);
    REQUIRE(got_exit_code);
    REQUIRE(exit_code == 0);
    std::ifstream probe_output(output_path);
    REQUIRE(probe_output.is_open());
    std::string expected;
    std::getline(probe_output, expected);
    if (!expected.empty() && expected.back() == '\r')
        expected.pop_back();
    if (!visual_studio_probe_has_workload(expected))
        SKIP("no Visual Studio installation with C++ tools");

    const auto version = exec_output(visual_studio_query("installationVersion"));
    INFO(version);
    REQUIRE(version == expected);
    CHECK(std::isdigit(static_cast<unsigned char>(version.front())));
    CHECK_FALSE(exec_output(visual_studio_query("displayName")).empty());
}

#else  // POSIX

TEST_CASE("shell_command_line leaves a POSIX command alone", "[cli][shell-quote]") {
    REQUIRE(shell_command_line("\"/a b/c\" 2>/dev/null") == "\"/a b/c\" 2>/dev/null");
    REQUIRE(exec_output("\"echo\" \"one two\" 2>/dev/null") == "one two");
}

TEST_CASE("shell_quote escapes backslash and quote on POSIX", "[cli][shell-quote][issue-776]") {
    REQUIRE(shell_quote(std::string("/usr/bin/git")) == "\"/usr/bin/git\"");
    REQUIRE(shell_quote(std::string("/path with spaces/git")) ==
            "\"/path with spaces/git\"");
    REQUIRE(shell_quote(std::string("a\\b")) == "\"a\\\\b\"");
    // Input:  say "hi"
    // Output: "say \"hi\""
    REQUIRE(shell_quote(std::string("say \"hi\"")) == "\"say \\\"hi\\\"\"");
}

TEST_CASE("shell_quote wraps empty and POSIX metacharacter arguments", "[cli][shell-quote]") {
    REQUIRE(shell_quote(std::string()) == "\"\"");
    REQUIRE(shell_quote(std::string("a;b$(c)`d e")) ==
            "\"a;b\\$(c)\\`d e\"");
}

TEST_CASE("shell_quote path overload matches string overload on POSIX", "[cli][shell-quote]") {
    const std::filesystem::path path = "/tmp/pulp path/with\"quote";
    REQUIRE(shell_quote(path) == shell_quote(path.string()));
}

#endif

// decode_system_status normalizes std::system()'s return into the child exit
// code so delegated commands keep their real codes (a child exit 2 must not
// truncate to 0). Tested directly here — cli_common.cpp is compiled into this
// target — so coverage doesn't depend on subprocess profile attribution.
TEST_CASE("decode_system_status maps std::system wait status to child exit code",
          "[cli][shell-quote][exit-code]") {
    // A shell that couldn't launch → 127, on every platform.
    REQUIRE(decode_system_status(-1) == 127);
#ifndef _WIN32
    // POSIX: std::system returns a waitpid status. A normal exit of code N is
    // encoded as (N << 8); decode must recover N.
    REQUIRE(decode_system_status(0) == 0);
    REQUIRE(decode_system_status(2 << 8) == 2);
    REQUIRE(decode_system_status(1 << 8) == 1);
    REQUIRE(decode_system_status(42 << 8) == 42);
    // Killed by a signal (low 7 bits = signal number, bit 7 clear) → 128 + sig.
    REQUIRE(decode_system_status(9) == 128 + 9);    // SIGKILL
    REQUIRE(decode_system_status(15) == 128 + 15);  // SIGTERM
#else
    // Windows: std::system already returns the child exit code; pass-through.
    REQUIRE(decode_system_status(0) == 0);
    REQUIRE(decode_system_status(2) == 2);
#endif
}

// A repo reached through a symlinked prefix must still contain its own
// children. macOS ships exactly this shape (/tmp -> private/tmp), and while the
// comparison was lexical a checkout under /tmp answered "outside" for paths
// plainly inside it. Callers use path_is_within to REFUSE work, so answering
// "outside" fails OPEN: `pulp create` scaffolded a standalone project into the
// Pulp checkout and exited 0 instead of rejecting it.
TEST_CASE("path_is_within resolves a symlinked root", "[cli][fs-safety][issue-643]") {
    namespace fs = std::filesystem;
    const auto base = fs::temp_directory_path() / "pulp-cli-symlink-containment";
    std::error_code ec;
    fs::remove_all(base, ec);
    const auto real = base / "real-root";
    fs::create_directories(real, ec);
    const auto link = base / "linked-root";
    fs::create_directory_symlink(real, link, ec);
    if (ec) {
        SUCCEED("symlink creation unsupported here");
        fs::remove_all(base, ec);
        return;
    }

    // Spelled through the symlink, tested against the real root, and vice versa.
    REQUIRE(path_is_within(link / "child", real));
    REQUIRE(path_is_within(real / "child", link));
    // The child need not exist yet — that is the point of weakly_canonical.
    REQUIRE(path_is_within(link / "not" / "created" / "yet", real));
    // A genuine sibling is still outside.
    REQUIRE_FALSE(path_is_within(base / "elsewhere", real));

    fs::remove_all(base, ec);
}
