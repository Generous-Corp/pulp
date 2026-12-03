// test_cli_tool_registry.cpp - deterministic tests for
// `tools/cli/tool_registry.cpp`.
//
// Coverage tranche for issue #643. These tests stay on local registry,
// discovery, archive extraction, uninstall, and command dispatch paths. They
// intentionally avoid network downloads, Python package installs, and running
// external tools from the registry. The video-proof artifact install test uses
// a tiny local zip.

#include <catch2/catch_test_macros.hpp>

#include "../tools/cli/tool_registry.hpp"
#include <pulp/platform/child_process.hpp>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace pulp::cli::tools;

namespace {

struct TempDir {
    fs::path path;

    TempDir() {
        auto base = fs::temp_directory_path();
        static std::atomic<int> seq{0};
        const int n = seq.fetch_add(1);
        path = base / ("pulp-cli-tool-registry-test-" +
                       std::to_string(reinterpret_cast<std::uintptr_t>(this)) +
                       "-" + std::to_string(n));
        fs::create_directories(path);
        std::error_code ec;
        auto canon = fs::weakly_canonical(path, ec);
        if (!ec) path = canon;
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct ScopedEnv {
    std::string key;
    bool had_value = false;
    std::string old_value;

    ScopedEnv(std::string k, const fs::path& value) : key(std::move(k)) {
        if (const char* existing = std::getenv(key.c_str())) {
            had_value = true;
            old_value = existing;
        }
        set(value.string());
    }

    ~ScopedEnv() {
#ifdef _WIN32
        _putenv_s(key.c_str(), had_value ? old_value.c_str() : "");
#else
        if (had_value)
            setenv(key.c_str(), old_value.c_str(), 1);
        else
            unsetenv(key.c_str());
#endif
    }

    void set(const std::string& value) {
#ifdef _WIN32
        _putenv_s(key.c_str(), value.c_str());
#else
        setenv(key.c_str(), value.c_str(), 1);
#endif
    }
};

struct ScopedCurrentPath {
    fs::path old_path = fs::current_path();

    explicit ScopedCurrentPath(const fs::path& path) {
        fs::current_path(path);
    }

    ~ScopedCurrentPath() {
        std::error_code ec;
        fs::current_path(old_path, ec);
    }
};

struct ScopedOutput {
    std::ostringstream out;
    std::ostringstream err;
    std::streambuf* old_out = std::cout.rdbuf(out.rdbuf());
    std::streambuf* old_err = std::cerr.rdbuf(err.rdbuf());

    ~ScopedOutput() {
        std::cout.rdbuf(old_out);
        std::cerr.rdbuf(old_err);
    }
};

void write_file(const fs::path& path, const std::string& body) {
    fs::create_directories(path.parent_path());
    std::ofstream f(path);
    f << body;
}

std::string read_file(const fs::path& path) {
    std::ifstream f(path);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

fs::path touch_file(const fs::path& path) {
    write_file(path, "fixture\n");
    return path;
}

std::string python_string_literal(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '\\' || c == '"') out += '\\', out += c;
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    out += '"';
    return out;
}

void create_zip_with_python(const fs::path& zip_path,
                            const std::vector<std::pair<std::string, std::string>>& entries) {
    auto script = zip_path.parent_path() / "make_zip.py";
    std::ostringstream py;
    py << "import zipfile\n";
    py << "z = zipfile.ZipFile(" << std::quoted(zip_path.string()) << ", 'w')\n";
    for (const auto& [name, body] : entries) {
        py << "z.writestr(" << std::quoted(name) << ", " << python_string_literal(body) << ")\n";
    }
    py << "z.close()\n";
    write_file(script, py.str());
    REQUIRE(std::system(("/usr/bin/python3 " + script.string()).c_str()) == 0);
}

std::string system_shell_tool_id() {
#ifdef _WIN32
    return "cmd.exe";
#else
    return "sh";
#endif
}

std::string quote_json(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

fs::path write_registry_fixture(const fs::path& root) {
    const auto platform = current_platform_key();
    auto path = root / "tool-registry.json";
    write_file(path, std::string(R"({
  "schema_version": 3,
  "tools": {
    "fixture-bin": {
      "display_name": "Fixture Binary",
      "category": "binary",
      "description": "Local binary fixture",
      "license": "MIT",
      "install_method": "binary_download",
      "pinned_version": "1.2.3",
      "requires_tools": ["uv"],
      "managed_by_pulp": false,
      "bundleable": true,
      "binary_sources": {
        ")") + quote_json(platform) + R"(": {
          "url_template": "https://example.invalid/fixture-${version}.tar.gz",
          "archive_format": "tar.gz",
          "binary_name": "fixture-bin"
        }
      }
    },
    "fixture-py": {
      "display_name": "Fixture Python",
      "category": "python_tool",
      "description": "Local Python fixture",
      "license": "Apache-2.0",
      "install_method": "python_pip",
      "pip_package": "fixture_tool",
      "pinned_version": "4.5.6",
      "requires_tools": ["uv"]
    },
    "fixture-npm": {
      "display_name": "Fixture npm",
      "category": "developer_tool",
      "description": "Local npm fixture",
      "license": "MIT",
      "install_method": "npm_package",
      "npm_package_root": "tools/local-ci",
      "npm_default_script": "smoke-video-proof",
      "pinned_version": "0.0.0",
      "install_scope": "machine",
      "distribution_lane": "tool_addon",
      "package_format": "not_pulp_add",
      "artifact_status": "source_tree_iteration",
      "artifact_policy": "fixture policy",
      "artifact_pack_command": "python3 tools/local-ci/pack_video_proof_tool.py --json",
      "artifact_pack_npm_script": "npm --prefix tools/local-ci run pack-video-proof-tool -- --json",
      "artifact_verify_command": "python3 tools/local-ci/pack_video_proof_tool.py --verify <manifest> --json",
      "artifact_manifest_schema": "pulp.video-proof-tool-package.v1"
    }
  }
}
)");
    return path;
}

ToolDescriptor binary_tool(std::string id, std::string binary_name = {}) {
    ToolDescriptor tool;
    tool.id = std::move(id);
    tool.display_name = tool.id;
    tool.install_method = "binary_download";
    tool.pinned_version = "1.2.3";
    if (binary_name.empty()) binary_name = tool.id;
    tool.binary_sources[current_platform_key()] = {
        "https://example.invalid/" + tool.id + "-${version}.tar.gz",
        "tar.gz",
        std::move(binary_name),
        {},
    };
    return tool;
}

fs::path managed_binary_path(const fs::path& home,
                             const std::string& id,
                             const std::string& version,
                             const std::string& binary_name) {
    return home / "tools" / id / version / binary_name;
}

void require_exec_ok(const std::string& command,
                     const std::vector<std::string>& args,
                     const fs::path& cwd = {}) {
    pulp::platform::ProcessOptions options;
    options.timeout_ms = 60000;
    if (!cwd.empty()) options.working_directory = cwd.string();
    auto r = pulp::platform::ChildProcess::run(command, args, options);
    INFO(command);
    INFO(r.stdout_output);
    INFO(r.stderr_output);
    REQUIRE(r.exit_code == 0);
}

}  // namespace

TEST_CASE("tool registry parses descriptors and reports malformed roots",
          "[cli][tool-registry][issue-643]") {
    TempDir tmp;
    auto registry_path = write_registry_fixture(tmp.path);

    auto loaded = load_tool_registry(registry_path);
    REQUIRE(loaded.error.empty());
    REQUIRE(loaded.registry.schema_version == 3);
    REQUIRE(loaded.registry.tools.size() == 3);

    const auto& bin = loaded.registry.tools.at("fixture-bin");
    REQUIRE(bin.id == "fixture-bin");
    REQUIRE(bin.display_name == "Fixture Binary");
    REQUIRE(bin.category == "binary");
    REQUIRE(bin.description == "Local binary fixture");
    REQUIRE(bin.license == "MIT");
    REQUIRE(bin.install_method == "binary_download");
    REQUIRE(bin.pinned_version == "1.2.3");
    REQUIRE(bin.requires_tools == std::vector<std::string>{"uv"});
    REQUIRE_FALSE(bin.managed_by_pulp);
    REQUIRE(bin.bundleable);
    REQUIRE(bin.binary_sources.at(current_platform_key()).archive_format == "tar.gz");
    REQUIRE(bin.binary_sources.at(current_platform_key()).binary_name == "fixture-bin");

    const auto& py = loaded.registry.tools.at("fixture-py");
    REQUIRE(py.install_method == "python_pip");
    REQUIRE(py.pip_package == "fixture_tool");
    REQUIRE(py.requires_tools == std::vector<std::string>{"uv"});
    REQUIRE(py.managed_by_pulp);
    REQUIRE_FALSE(py.bundleable);

    const auto& npm = loaded.registry.tools.at("fixture-npm");
    REQUIRE(npm.install_method == "npm_package");
    REQUIRE(npm.npm_package_root == "tools/local-ci");
    REQUIRE(npm.npm_default_script == "smoke-video-proof");
    REQUIRE(npm.pinned_version == "0.0.0");
    REQUIRE(npm.install_scope == "machine");
    REQUIRE(npm.distribution_lane == "tool_addon");
    REQUIRE(npm.package_format == "not_pulp_add");
    REQUIRE(npm.artifact_status == "source_tree_iteration");
    REQUIRE(npm.artifact_policy == "fixture policy");
    REQUIRE(npm.artifact_pack_command == "python3 tools/local-ci/pack_video_proof_tool.py --json");
    REQUIRE(npm.artifact_pack_npm_script == "npm --prefix tools/local-ci run pack-video-proof-tool -- --json");
    REQUIRE(npm.artifact_verify_command == "python3 tools/local-ci/pack_video_proof_tool.py --verify <manifest> --json");
    REQUIRE(npm.artifact_manifest_schema == "pulp.video-proof-tool-package.v1");

    auto missing = load_tool_registry(tmp.path / "missing.json");
    REQUIRE(missing.registry.tools.empty());
    REQUIRE(missing.error.find("Cannot read tool registry") != std::string::npos);

    write_file(tmp.path / "array.json", "[]");
    auto malformed = load_tool_registry(tmp.path / "array.json");
    REQUIRE(malformed.registry.tools.empty());
    REQUIRE(malformed.error == "Tool registry is not a valid JSON object");
}

TEST_CASE("tool registry parses optional project-importer fields",
          "[cli][tool-registry][import][issue-290]") {
    TempDir tmp;
    // A framework-importer add-on tool declares the optional importer fields.
    // Vendor-agnostic: framework ids are neutral DATA, no vendor token.
    write_file(tmp.path / "importer.json", R"({
  "schema_version": 1,
  "tools": {
    "import-example-framework": {
      "display_name": "Example Framework Importer",
      "category": "python_tool",
      "install_method": "python_pip",
      "pip_package": "pulp_import_example",
      "pinned_version": "0.1.0",
      "frameworks": ["example-framework", "example-framework-lite"],
      "spi_min": 0,
      "spi_max": 0,
      "sdk_min": "0.78.0",
      "sdk_max": "1.0.0",
      "capabilities": ["detect", "analyze", "emit"],
      "health_check": "import-example-framework --selftest"
    },
    "plain-tool": {
      "display_name": "Plain Tool",
      "category": "binary",
      "install_method": "binary_download"
    }
  }
})");
    auto loaded = load_tool_registry(tmp.path / "importer.json");
    REQUIRE(loaded.error.empty());

    const auto& imp = loaded.registry.tools.at("import-example-framework");
    REQUIRE(imp.frameworks ==
            std::vector<std::string>{"example-framework", "example-framework-lite"});
    REQUIRE(imp.spi_min == 0);
    REQUIRE(imp.spi_max == 0);
    REQUIRE(imp.sdk_min == "0.78.0");
    REQUIRE(imp.sdk_max == "1.0.0");
    REQUIRE(imp.capabilities ==
            std::vector<std::string>{"detect", "analyze", "emit"});
    REQUIRE(imp.health_check == "import-example-framework --selftest");

    // A tool without importer fields parses them as their empty defaults.
    const auto& plain = loaded.registry.tools.at("plain-tool");
    REQUIRE(plain.frameworks.empty());
    REQUIRE(plain.spi_min == 0);
    REQUIRE(plain.spi_max == 0);
    REQUIRE(plain.sdk_min.empty());
    REQUIRE(plain.sdk_max.empty());
    REQUIRE(plain.capabilities.empty());
    REQUIRE(plain.health_check.empty());
}

TEST_CASE("tool registry parses in-tree python source_dir + module fields",
          "[cli][tool-registry]") {
    TempDir tmp;
    // An IN-TREE python tool installs from a repo-relative source dir rather
    // than a PyPI release, and runs a specific `-m` module from its wrapper.
    write_file(tmp.path / "source.json", R"({
  "schema_version": 1,
  "tools": {
    "in-tree-tool": {
      "display_name": "In-Tree Tool",
      "category": "python_tool",
      "install_method": "python_pip",
      "source_dir": "tools/audio/quality-lab",
      "module": "quality_lab.cli",
      "pinned_version": "0.1.0",
      "requires_tools": ["uv"]
    },
    "pypi-tool": {
      "display_name": "PyPI Tool",
      "category": "python_tool",
      "install_method": "python_pip",
      "pip_package": "somepkg",
      "pinned_version": "1.2.3"
    }
  }
})");
    auto loaded = load_tool_registry(tmp.path / "source.json");
    REQUIRE(loaded.error.empty());

    const auto& src = loaded.registry.tools.at("in-tree-tool");
    REQUIRE(src.source_dir == "tools/audio/quality-lab");
    REQUIRE(src.module == "quality_lab.cli");
    REQUIRE(src.pip_package.empty());            // source install needs no PyPI name
    REQUIRE(src.requires_tools == std::vector<std::string>{"uv"});

    // A classic PyPI tool leaves source_dir/module empty (defaults).
    const auto& pypi = loaded.registry.tools.at("pypi-tool");
    REQUIRE(pypi.source_dir.empty());
    REQUIRE(pypi.module.empty());
    REQUIRE(pypi.pip_package == "somepkg");
}

TEST_CASE("shipped registry registers audio-quality-lab as an in-tree python tool",
          "[cli][tool-registry]") {
    // Guard the real registry entry so a rename/typo in source_dir or module
    // (which would break `pulp tool install audio-quality-lab`) fails a test.
    auto reg_path = find_tool_registry_path();
    if (reg_path.empty() || !fs::exists(reg_path)) {
        SKIP("tool-registry.json not locatable in this build layout");
    }
    auto loaded = load_tool_registry(reg_path);
    REQUIRE(loaded.error.empty());
    auto it = loaded.registry.tools.find("audio-quality-lab");
    REQUIRE(it != loaded.registry.tools.end());
    REQUIRE(it->second.install_method == "python_pip");
    REQUIRE(it->second.source_dir == "tools/audio/quality-lab");
    REQUIRE(it->second.module == "quality_lab.cli");
}

TEST_CASE("python install spec + run module resolve in-tree vs PyPI tools",
          "[cli][tool-registry]") {
    // The pip-install target and the `python -m <module>` the wrapper runs are
    // the core of the install branch; exercise the resolution directly.
    SECTION("in-tree tool installs from <repo_root>/<source_dir>") {
        ToolDescriptor t;
        t.source_dir = "tools/audio/quality-lab";
        t.module = "quality_lab.cli";
        t.pip_package = "";            // source install carries no PyPI name
        t.pinned_version = "0.1.0";
        REQUIRE(python_pip_install_spec(t, fs::path("/repo")) ==
                (fs::path("/repo") / "tools/audio/quality-lab").string());
        REQUIRE(python_run_module(t) == "quality_lab.cli");
    }
    SECTION("classic PyPI tool installs <pip_package>==<version>, runs that module") {
        ToolDescriptor t;
        t.pip_package = "pydub";
        t.pinned_version = "0.25.1";
        REQUIRE(python_pip_install_spec(t, fs::path("/repo")) == "pydub==0.25.1");
        REQUIRE(python_run_module(t) == "pydub");  // module defaults to pip_package
    }
    SECTION("module overrides pip_package for the run wrapper (yt-dlp -> yt_dlp)") {
        ToolDescriptor t;
        t.pip_package = "yt-dlp";
        t.module = "yt_dlp";
        t.pinned_version = "2025.3.31";
        REQUIRE(python_pip_install_spec(t, fs::path("/repo")) == "yt-dlp==2025.3.31");
        REQUIRE(python_run_module(t) == "yt_dlp");
    }
}

TEST_CASE("python install fails cleanly when an in-tree source_dir is absent",
          "[cli][tool-registry]") {
    // A user with only the `pulp` binary (no source checkout) must get a clear
    // message, not a raw pip failure or a half-made venv. Point a source_dir
    // tool at a registry whose repo root has no such directory.
    TempDir tmp;
    // repo_root_from_registry() = <dir of registry>/../.. , so a registry at
    // tmp/tools/packages/ gives repo_root = tmp. The source_dir below resolves
    // under tmp and is intentionally absent.
    fs::create_directories(tmp.path / "tools" / "packages");
    auto reg_path = tmp.path / "tools" / "packages" / "tool-registry.json";
    write_file(reg_path, R"({
  "schema_version": 1,
  "tools": {
    "uv": { "display_name": "uv", "category": "runtime", "install_method": "binary_download" },
    "ghost-tool": {
      "display_name": "Ghost Tool",
      "category": "python_tool",
      "install_method": "python_pip",
      "source_dir": "tools/audio/does-not-exist",
      "module": "ghost.cli",
      "pinned_version": "0.1.0",
      "requires_tools": ["uv"]
    }
  }
})");
    auto loaded = load_tool_registry(reg_path);
    REQUIRE(loaded.error.empty());
    const auto& ghost = loaded.registry.tools.at("ghost-tool");

    // The guard runs before any uv/venv work, so this returns a clean error
    // (not a raw pip failure) without needing uv on the test machine.
    auto result = install_python_tool(ghost, loaded.registry, reg_path, /*force=*/true);
    REQUIRE_FALSE(result.ok);
    REQUIRE(result.error.find("does-not-exist") != std::string::npos);
    REQUIRE(result.error.find("source checkout") != std::string::npos);
}

TEST_CASE("tool registry accepts empty and partial descriptor shapes",
          "[cli][tool-registry][issue-643]") {
    TempDir tmp;

    write_file(tmp.path / "empty-tools.json", R"({
  "schema_version": 4
}
)");
    auto empty_tools = load_tool_registry(tmp.path / "empty-tools.json");
    REQUIRE(empty_tools.error.empty());
    REQUIRE(empty_tools.registry.schema_version == 4);
    REQUIRE(empty_tools.registry.tools.empty());

    write_file(tmp.path / "array-tools.json", R"({
  "schema_version": 5,
  "tools": []
}
)");
    auto array_tools = load_tool_registry(tmp.path / "array-tools.json");
    REQUIRE(array_tools.error.empty());
    REQUIRE(array_tools.registry.schema_version == 5);
    REQUIRE(array_tools.registry.tools.empty());

    write_file(tmp.path / "partial.json", std::string(R"({
  "tools": {
    "partial-tool": {
      "binary_sources": {
        ")") + quote_json(current_platform_key()) + R"(": {}
      }
    }
  }
}
)");
    auto partial = load_tool_registry(tmp.path / "partial.json");
    REQUIRE(partial.error.empty());
    REQUIRE(partial.registry.tools.size() == 1);
    const auto& tool = partial.registry.tools.at("partial-tool");
    REQUIRE(tool.id == "partial-tool");
    REQUIRE(tool.display_name.empty());
    REQUIRE(tool.managed_by_pulp);
    REQUIRE_FALSE(tool.bundleable);
    REQUIRE(tool.npm_package_root.empty());
    REQUIRE(tool.npm_default_script.empty());
    REQUIRE(tool.install_scope.empty());
    REQUIRE(tool.distribution_lane.empty());
    REQUIRE(tool.package_format.empty());
    REQUIRE(tool.artifact_status.empty());
    REQUIRE(tool.artifact_policy.empty());
    REQUIRE(tool.artifact_pack_command.empty());
    REQUIRE(tool.artifact_pack_npm_script.empty());
    REQUIRE(tool.artifact_verify_command.empty());
    REQUIRE(tool.artifact_manifest_schema.empty());
    REQUIRE(tool.binary_sources.count(current_platform_key()) == 1);
    REQUIRE(tool.binary_sources.at(current_platform_key()).binary_name.empty());
}

TEST_CASE("tool registry extracts zip archives with literal paths",
          "[cli][tool-registry][archive][issue-643]") {
    TempDir tmp;
    auto payload = tmp.path / "payload";
    write_file(payload / "nested" / "fixture.txt", "zip fixture\n");
    auto archive = tmp.path / "fixture.zip";
    auto dest = tmp.path / "out zip";

    require_exec_ok("cmake", {"-E", "tar", "cf", archive.string(), "--format=zip", "--", "nested/fixture.txt"}, payload);

    REQUIRE(extract_archive(archive, dest, "zip"));
    REQUIRE(fs::exists(dest / "nested" / "fixture.txt"));
}

TEST_CASE("tool registry extracts tar.xz archives without shell quoting",
          "[cli][tool-registry][archive][issue-643]") {
    TempDir tmp;
    auto payload = tmp.path / "payload";
    write_file(payload / "nested" / "fixture.txt", "tar fixture\n");
    auto archive = tmp.path / "fixture.tar.xz";
    auto dest = tmp.path / "out tar";

    require_exec_ok("tar", {"cJf", archive.string(), "-C", payload.string(), "."});

    REQUIRE(extract_archive(archive, dest, "tar.xz"));
    REQUIRE(fs::exists(dest / "nested" / "fixture.txt"));
}

// Links, FIFOs and modes are POSIX here: the Windows extractor is bsdtar,
// covered by the Windows gate.
#ifndef _WIN32
namespace {
// The output directory holds nothing (or does not exist), and no staging
// sibling was left behind.
void require_nothing_extracted(const fs::path& dest) {
    std::error_code ec;
    REQUIRE((!fs::exists(dest) || fs::is_empty(dest, ec)));
    for (const auto& entry : fs::directory_iterator(dest.parent_path()))
        REQUIRE(entry.path().filename().string().find(".extract-") == std::string::npos);
}
} // namespace

// A downloaded archive may not carry links: after extraction a read of a path
// inside the tree could otherwise reach a file outside it.
TEST_CASE("tool registry refuses an archive that holds a symbolic link",
          "[cli][tool-registry][archive][links]") {
    // Every link is refused, one that points inside the tree too: what it
    // points at can change after the check. tar keeps an escaping link as is;
    // macOS unzip already refuses one, so the zip case links inside.
    TempDir tmp;
    write_file(tmp.path / "outside.txt", "outside\n");
    for (const std::string format : {"tar.gz", "tar.xz", "zip"}) {
        INFO(format);
        auto payload = tmp.path / ("payload-" + format);
        write_file(payload / "bin" / "tool", "#!/bin/sh\n");
        const bool zip = format == "zip";
        fs::create_symlink(zip ? "tool" : "../../outside.txt", payload / "bin" / "link");
        auto archive = tmp.path / ("links." + format);
        if (zip)
            require_exec_ok("zip", {"-q", "-r", "-y", archive.string(), "bin"}, payload);
        else
            require_exec_ok("tar", {format == "tar.gz" ? "czf" : "cJf", archive.string(), "-C",
                                    payload.string(), "."});
        auto dest = tmp.path / ("out-" + format);
        std::string error;
        REQUIRE_FALSE(extract_archive(archive, dest, format, &error));
        INFO(error);
        CHECK(error.find("bin/link is a symbolic link") != std::string::npos);
        require_nothing_extracted(dest);
    }
}

TEST_CASE("tool registry refuses an archive that holds a hard link",
          "[cli][tool-registry][archive][links]") {
    TempDir tmp;
    auto payload = tmp.path / "payload";
    write_file(payload / "data" / "a.txt", "shared\n");
    fs::create_hard_link(payload / "data" / "a.txt", payload / "data" / "b.txt");
    auto archive = tmp.path / "hardlink.tar.gz";
    // tar records the second name as a hard-link entry to the first.
    require_exec_ok("tar", {"czf", archive.string(), "-C", payload.string(), "."});
    auto dest = tmp.path / "out";
    std::string error;
    REQUIRE_FALSE(extract_archive(archive, dest, "tar.gz", &error));
    CHECK(error.find("is a hard link") != std::string::npos);
    require_nothing_extracted(dest);
}

// A link followed by a member beneath its name: extracting that pair writes
// through the link, outside the output directory, before any walk of the
// result could object. The member list is refused before anything is written.
TEST_CASE("tool registry refuses a link-then-file archive before writing",
          "[cli][tool-registry][archive][links]") {
    TempDir tmp;
    auto outside = tmp.path / "outside";
    write_file(outside / "pwn.txt", "original\n");
    auto first = tmp.path / "first";
    auto second = tmp.path / "second";
    fs::create_directories(first);
    fs::create_symlink(outside, first / "esc");
    write_file(second / "esc" / "pwn.txt", "overwritten\n");
    write_file(second / "esc" / "new.txt", "planted\n");
    for (const std::string format : {"tar.gz", "zip"}) {
        INFO(format);
        auto archive = tmp.path / ("escape." + format);
        if (format == "zip") {
            require_exec_ok("zip", {"-q", "-y", archive.string(), "esc"}, first);
            require_exec_ok("zip", {"-q", archive.string(), "esc/pwn.txt", "esc/new.txt"}, second);
        } else {
            require_exec_ok("tar", {"czf", archive.string(), "-C", first.string(), "esc", "-C",
                                    second.string(), "esc/pwn.txt", "esc/new.txt"});
        }
        auto dest = tmp.path / ("out-" + format);
        std::string error;
        REQUIRE_FALSE(extract_archive(archive, dest, format, &error));
        INFO(error);
        // Refused by the member list, not by an extractor that happened to
        // object: the reason names the link entry itself.
        CHECK(error.find("esc is a symbolic link") != std::string::npos);
        CHECK(read_file(outside / "pwn.txt") == "original\n");
        CHECK_FALSE(fs::exists(outside / "new.txt"));
        require_nothing_extracted(dest);
    }
}

TEST_CASE("tool registry refuses member names that leave the output directory",
          "[cli][tool-registry][archive][links]") {
    TempDir tmp;
    write_file(tmp.path / "payload" / "inner.txt", "inner\n");
    write_file(tmp.path / "sibling.txt", "sibling\n");
    struct Case {
        std::string member;
        std::string reason;
    };
    for (const auto& c : {Case{"../sibling.txt", "climbs out of the archive"},
                          Case{(tmp.path / "sibling.txt").string(), "is an absolute path"}}) {
        INFO(c.member);
        auto archive = tmp.path / "names.tar.gz";
        fs::remove(archive);
        // -P keeps the name as given; without it tar would rewrite it.
        require_exec_ok(
            "tar", {"-czPf", archive.string(), "-C", (tmp.path / "payload").string(), c.member});
        auto dest = tmp.path / "out";
        std::string error;
        REQUIRE_FALSE(extract_archive(archive, dest, "tar.gz", &error));
        CHECK(error.find(c.reason) != std::string::npos);
        require_nothing_extracted(dest);
    }
}

TEST_CASE("tool registry refuses an archive that holds a FIFO",
          "[cli][tool-registry][archive][links]") {
    // A FIFO hangs the first read of its path, so it is refused like a link:
    // by the member list, and by the walk of an extracted tree.
    TempDir tmp;
    auto payload = tmp.path / "payload";
    fs::create_directories(payload);
    REQUIRE(::mkfifo((payload / "pipe").c_str(), 0600) == 0);
    CHECK(archive_link_entry(payload) == "pipe is not a regular file or directory");
    auto archive = tmp.path / "fifo.tar.gz";
    require_exec_ok("tar", {"czf", archive.string(), "-C", payload.string(), "pipe"});
    auto dest = tmp.path / "out";
    std::string error;
    REQUIRE_FALSE(extract_archive(archive, dest, "tar.gz", &error));
    CHECK(error.find("pipe is not a regular file or directory") != std::string::npos);
    require_nothing_extracted(dest);
}

TEST_CASE("tool registry extracts a read-only directory and leaves no staging",
          "[cli][tool-registry][archive][links]") {
    TempDir tmp;
    auto payload = tmp.path / "payload";
    write_file(payload / "ro" / "file.txt", "read only\n");
    fs::permissions(payload / "ro", fs::perms::owner_read | fs::perms::owner_exec |
                                        fs::perms::group_read | fs::perms::group_exec |
                                        fs::perms::others_read | fs::perms::others_exec);
    auto archive = tmp.path / "ro.tar.gz";
    require_exec_ok("tar", {"czf", archive.string(), "-C", payload.string(), "ro"});
    const auto restore = [](const fs::path& dir) {
        std::error_code ec;
        fs::permissions(dir, fs::perms::owner_all, fs::perm_options::add, ec);
    };
    restore(payload / "ro");
    // An absent output directory takes the tree whole; an occupied one gets
    // each top-level entry moved in.
    auto fresh = tmp.path / "fresh";
    auto occupied = tmp.path / "occupied";
    write_file(occupied / "kept.txt", "kept\n");
    for (const auto& dest : {fresh, occupied}) {
        INFO(dest.string());
        std::string error;
        const bool extracted = extract_archive(archive, dest, "tar.gz", &error);
        INFO(error);
        REQUIRE(extracted);
        CHECK(read_file(dest / "ro" / "file.txt") == "read only\n");
        for (const auto& entry : fs::directory_iterator(tmp.path))
            CHECK(entry.path().filename().string().find(".extract-") == std::string::npos);
        restore(dest / "ro");
    }
    CHECK(read_file(occupied / "kept.txt") == "kept\n");
}

// Writes into a directory that already exists, the way tar does: nothing the
// archive does not name is touched, and the directory keeps its own mode.
TEST_CASE("tool registry extracts into an existing tree without losing its files",
          "[cli][tool-registry][archive][links]") {
    TempDir tmp;
    auto payload = tmp.path / "payload";
    write_file(payload / "shared" / "from-archive.txt", "new\n");
    write_file(payload / "shared" / "replaced.txt", "archive version\n");
    auto archive = tmp.path / "overlay.tar.gz";
    require_exec_ok("tar", {"czf", archive.string(), "-C", payload.string(), "shared"});
    auto dest = tmp.path / "occupied";
    write_file(dest / "shared" / "kept.txt", "kept\n");
    write_file(dest / "shared" / "replaced.txt", "old version\n");
    write_file(dest / "top.txt", "top\n");
    fs::permissions(dest, fs::perms::owner_all, fs::perm_options::replace);
    std::string error;
    const bool extracted = extract_archive(archive, dest, "tar.gz", &error);
    INFO(error);
    REQUIRE(extracted);
    CHECK(read_file(dest / "shared" / "kept.txt") == "kept\n");
    CHECK(read_file(dest / "shared" / "from-archive.txt") == "new\n");
    CHECK(read_file(dest / "shared" / "replaced.txt") == "archive version\n");
    CHECK(read_file(dest / "top.txt") == "top\n");
    CHECK((fs::status(dest).permissions() & fs::perms::mask) == fs::perms::owner_all);
}

TEST_CASE("tool registry merges through the directories it opened",
          "[cli][tool-registry][archive][links][security]") {
    // While the merge is inside the destination's `lib`, something renames
    // that directory away and puts a link to an outside directory in its
    // place. The merge keeps writing into the directory it opened, so nothing
    // lands outside.
    TempDir tmp;
    auto payload = tmp.path / "payload";
    write_file(payload / "lib" / "new.txt", "from the archive\n");
    auto archive = tmp.path / "overlay.tar.gz";
    require_exec_ok("tar", {"czf", archive.string(), "-C", payload.string(), "lib"});
    auto dest = tmp.path / "occupied";
    write_file(dest / "lib" / "old.txt", "old\n");
    auto outside = tmp.path / "outside";
    fs::create_directories(outside);
    set_extract_merge_hook_for_testing([&](const fs::path& into) {
        if (into != dest / "lib")
            return;
        fs::rename(dest / "lib", dest / "lib-moved");
        fs::create_directory_symlink(outside, dest / "lib");
    });
    std::string error;
    const bool extracted = extract_archive(archive, dest, "tar.gz", &error);
    set_extract_merge_hook_for_testing({});
    INFO(error);
    REQUIRE(extracted);
    CHECK(fs::is_empty(outside));
    CHECK(read_file(dest / "lib-moved" / "new.txt") == "from the archive\n");
    CHECK(read_file(dest / "lib-moved" / "old.txt") == "old\n");
}

TEST_CASE("tool registry gives a new destination the mode its umask allows",
          "[cli][tool-registry][archive][links]") {
    TempDir tmp;
    auto payload = tmp.path / "payload";
    write_file(payload / "f.txt", "x\n");
    auto archive = tmp.path / "plain.tar.gz";
    require_exec_ok("tar", {"czf", archive.string(), "-C", payload.string(), "f.txt"});
    const auto old_mask = ::umask(077);
    auto strict = tmp.path / "strict";
    const bool strict_ok = extract_archive(archive, strict, "tar.gz");
    ::umask(022);
    auto open = tmp.path / "open";
    const bool open_ok = extract_archive(archive, open, "tar.gz");
    ::umask(old_mask);
    REQUIRE(strict_ok);
    REQUIRE(open_ok);
    CHECK((fs::status(strict).permissions() & fs::perms::mask) == fs::perms::owner_all);
    CHECK((fs::status(open).permissions() & fs::perms::mask) ==
          (fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
           fs::perms::others_read | fs::perms::others_exec));
}

TEST_CASE("tool registry refuses a destination that is a link to a directory",
          "[cli][tool-registry][archive][links]") {
    TempDir tmp;
    auto payload = tmp.path / "payload";
    write_file(payload / "shared" / "new.txt", "new\n");
    auto archive = tmp.path / "a.tar.gz";
    require_exec_ok("tar", {"czf", archive.string(), "-C", payload.string(), "shared"});
    auto target = tmp.path / "target";
    write_file(target / "shared" / "precious.txt", "precious\n");
    auto dest = tmp.path / "dest-link";
    fs::create_directory_symlink(target, dest);
    std::string error;
    REQUIRE_FALSE(extract_archive(archive, dest, "tar.gz", &error));
    CHECK(error.find("not a real directory") != std::string::npos);
    CHECK(read_file(target / "shared" / "precious.txt") == "precious\n");
    CHECK_FALSE(fs::exists(target / "shared" / "new.txt"));
    for (const auto& entry : fs::directory_iterator(tmp.path))
        CHECK(entry.path().filename().string().find(".extract-") == std::string::npos);
}

TEST_CASE("tool registry extracts into a bare relative destination",
          "[cli][tool-registry][archive][links]") {
    TempDir tmp;
    auto payload = tmp.path / "payload";
    write_file(payload / "f.txt", "x\n");
    auto archive = tmp.path / "plain.tar.gz";
    require_exec_ok("tar", {"czf", archive.string(), "-C", payload.string(), "f.txt"});
    const auto before = fs::current_path();
    fs::current_path(tmp.path);
    std::string error;
    const bool extracted = extract_archive(archive, "bare-out", "tar.gz", &error);
    // A refused archive must clean up its sibling staging directory too.
    write_file(tmp.path / "esc-payload" / "f", "x\n");
    fs::create_symlink("f", tmp.path / "esc-payload" / "l");
    require_exec_ok("tar", {"czf", (tmp.path / "bad.tar.gz").string(), "-C",
                            (tmp.path / "esc-payload").string(), "."});
    std::string bad_error;
    const bool bad = extract_archive("bad.tar.gz", "bare-bad", "tar.gz", &bad_error);
    fs::current_path(before);
    INFO(error);
    REQUIRE(extracted);
    CHECK(read_file(tmp.path / "bare-out" / "f.txt") == "x\n");
    REQUIRE_FALSE(bad);
    CHECK_FALSE(fs::exists(tmp.path / "bare-bad"));
    for (const auto& entry : fs::directory_iterator(tmp.path))
        CHECK(entry.path().filename().string().find(".extract-") == std::string::npos);
}

TEST_CASE("tool registry refuses an archive that is not the one its checksum names",
          "[cli][tool-registry][archive][links]") {
    TempDir tmp;
    write_file(tmp.path / "good" / "f.txt", "good\n");
    write_file(tmp.path / "other" / "f.txt", "other\n");
    auto good = tmp.path / "good.tar.gz";
    auto other = tmp.path / "other.tar.gz";
    require_exec_ok("tar", {"czf", good.string(), "-C", (tmp.path / "good").string(), "f.txt"});
    require_exec_ok("tar", {"czf", other.string(), "-C", (tmp.path / "other").string(), "f.txt"});
    const auto good_sha = sha256_file_hex(good);
    auto matching = tmp.path / "matching";
    std::string error;
    const bool ok = extract_archive(good, matching, "tar.gz", &error, good_sha);
    INFO(error);
    REQUIRE(ok);
    CHECK(read_file(matching / "f.txt") == "good\n");
    // The bytes that are read are checked against the digest, not the path.
    auto mismatched = tmp.path / "mismatched";
    REQUIRE_FALSE(extract_archive(other, mismatched, "tar.gz", &error, good_sha));
    CHECK(error.find("changed after its checksum was verified") != std::string::npos);
    CHECK_FALSE(fs::exists(mismatched));
}

TEST_CASE("the extracted-tree walk fails closed on a directory it cannot read",
          "[cli][tool-registry][archive][links]") {
    if (::geteuid() == 0)
        SKIP("root reads every directory");
    TempDir tmp;
    write_file(tmp.path / "tree" / "ok" / "f.txt", "x\n");
    write_file(tmp.path / "tree" / "locked" / "g.txt", "x\n");
    fs::permissions(tmp.path / "tree" / "locked", fs::perms::none);
    const auto result = archive_link_entry(tmp.path / "tree");
    fs::permissions(tmp.path / "tree" / "locked", fs::perms::owner_all);
    CHECK(result.rfind("unreadable:", 0) == 0);
}
#endif // _WIN32

TEST_CASE("tool registry extracts an archive whose path holds a quote",
          "[cli][tool-registry][archive][links]") {
    // Control for the link refusals: a plain archive still extracts, even
    // from and into paths a shell would have split.
    TempDir tmp;
    auto payload = tmp.path / "payload";
    write_file(payload / "nested" / "fixture.txt", "plain\n");
    auto archive = tmp.path / "it's.tar.gz";
    require_exec_ok("tar", {"czf", archive.string(), "-C", payload.string(), "."});
    auto dest = tmp.path / "out 'quoted'";
    std::string error;
    const bool extracted = extract_archive(archive, dest, "tar.gz", &error);
    INFO(error);
    REQUIRE(extracted);
    REQUIRE(fs::exists(dest / "nested" / "fixture.txt"));
    CHECK(archive_link_entry(dest).empty());
}

TEST_CASE("tool registry rejects unsupported archive formats",
          "[cli][tool-registry][archive][issue-643]") {
    TempDir tmp;
    auto archive = touch_file(tmp.path / "fixture.unsupported");
    REQUIRE_FALSE(extract_archive(archive, tmp.path / "out", "rar"));
}

TEST_CASE("install_binary_tool defers a bare (un-archived) binary source",
          "[cli][tool-registry]") {
    // A source with no archive_format (e.g. Perfetto's trace_processor_shell) is
    // owned by the SHA-256-verified fetcher, not this generic installer. It must
    // skip cleanly — never download to example.invalid, never try to untar a raw
    // binary — so an `--all` sweep reaching here does not error.
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "home"};
    auto tool = binary_tool("trace-processor", "trace_processor_shell");
    tool.binary_sources[current_platform_key()].archive_format.clear();

    auto result = install_binary_tool(tool, /*force=*/false);
    REQUIRE(result.ok);                       // skipped, not a failed download
    REQUIRE(result.error.empty());
    REQUIRE(result.installed_version == tool.pinned_version);
    // Nothing was written to the managed tree.
    REQUIRE_FALSE(fs::exists(tmp.path / "home" / "tools" / "trace-processor"));
}

// ── Binary download verification ──
//
// A local tar.gz served over file:// stands in for a release asset, so these
// exercise the real download, digest, extract and manifest path with no network.

struct VerifiedToolFixture {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "home"};
    fs::path assets = tmp.path / "assets";
    ToolDescriptor tool;

    explicit VerifiedToolFixture(const std::string& id) {
        tool = binary_tool(id);
        tool.binary_sources[current_platform_key()].url_template =
            "file://" + assets.generic_string() + "/" + id + "-${version}.tar.gz";
    }

    // Publish an asset for `version` whose binary prints `body`; returns its digest.
    std::string publish(const std::string& version, const std::string& body) {
        auto payload = tmp.path / ("payload-" + version);
        write_file(payload / "bin" / tool.id, body);
        fs::create_directories(assets);
        auto archive = assets / (tool.id + "-" + version + ".tar.gz");
        require_exec_ok("tar", {"czf", archive.string(), "-C", payload.string(), "."});
        return sha256_file_hex(archive);
    }

    fs::path installed(const std::string& version) const {
        return managed_binary_path(tmp.path / "home", tool.id, version, tool.id);
    }
};

TEST_CASE("install_binary_tool installs a registry pin whose sha256 matches",
          "[cli][tool-registry][install][sha256]") {
#ifdef _WIN32
    SKIP("downloads through curl file:// on Unix hosts");
#endif
    VerifiedToolFixture fx("verified-ok");
    auto digest = fx.publish("1.2.3", "pinned\n");
    REQUIRE(digest.size() == 64);
    fx.tool.binary_sources[current_platform_key()].sha256 = digest;

    auto result = install_binary_tool(fx.tool, /*force=*/true);
    INFO(result.error);
    REQUIRE(result.ok);
    REQUIRE(result.verification == "sha256-verified");
    REQUIRE(result.sha256 == digest);
    REQUIRE(result.installed_version == "1.2.3");
    REQUIRE(read_file(fx.installed("1.2.3")) == "pinned\n");
    auto manifest = read_file(fx.installed("1.2.3").parent_path() / "manifest.json");
    REQUIRE(manifest.find("\"verification\": \"sha256-verified\"") != std::string::npos);
    REQUIRE(manifest.find("\"sha256\": \"" + digest + "\"") != std::string::npos);
    REQUIRE(manifest.find("\"version_source\": \"registry pin\"") != std::string::npos);
}

TEST_CASE("install_binary_tool refuses a registry pin whose sha256 differs",
          "[cli][tool-registry][install][sha256]") {
#ifdef _WIN32
    SKIP("downloads through curl file:// on Unix hosts");
#endif
    VerifiedToolFixture fx("verified-bad");
    auto digest = fx.publish("1.2.3", "tampered\n");
    const std::string expected(64, 'a');
    fx.tool.binary_sources[current_platform_key()].sha256 = expected;

    auto result = install_binary_tool(fx.tool, /*force=*/true);
    REQUIRE_FALSE(result.ok);
    for (const std::string& needle :
         {std::string("SHA-256 mismatch for verified-bad 1.2.3"), current_platform_key(),
          "expected " + expected, "found " + digest, std::string("Fix:")}) {
        INFO(result.error);
        REQUIRE(result.error.find(needle) != std::string::npos);
    }
    REQUIRE_FALSE(fs::exists(fx.installed("1.2.3")));
    REQUIRE_FALSE(
        fs::exists(fx.tmp.path / "home" / "tools" / ".downloads" / "verified-bad-1.2.3.tar.gz"));
}

TEST_CASE("install_binary_tool refuses a registry pin with no recorded sha256",
          "[cli][tool-registry][install][sha256]") {
    VerifiedToolFixture fx("verified-missing");
    auto result = install_binary_tool(fx.tool, /*force=*/true);
    REQUIRE_FALSE(result.ok);
    REQUIRE(result.error.find("has no recorded sha256") != std::string::npos);
    REQUIRE_FALSE(fs::exists(fx.installed("1.2.3")));
}

TEST_CASE("install_binary_tool installs an overridden version as unverified-version",
          "[cli][tool-registry][install][sha256][override]") {
#ifdef _WIN32
    SKIP("downloads through curl file:// on Unix hosts");
#endif
    SECTION("PULP_TOOL_<ID>_VERSION") {
        VerifiedToolFixture fx("override-env");
        fx.tool.binary_sources[current_platform_key()].sha256 = fx.publish("1.2.3", "pin\n");
        auto observed = fx.publish("2.0.0", "newer\n");
        ScopedEnv version{"PULP_TOOL_OVERRIDE_ENV_VERSION", "2.0.0"};

        auto result = install_binary_tool(fx.tool, /*force=*/true);
        INFO(result.error);
        REQUIRE(result.ok);
        REQUIRE(result.installed_version == "2.0.0");
        REQUIRE(result.verification == "unverified-version");
        REQUIRE(result.sha256 == observed);
        REQUIRE(read_file(fx.installed("2.0.0")) == "newer\n");
        auto manifest = read_file(fx.installed("2.0.0").parent_path() / "manifest.json");
        REQUIRE(manifest.find("\"verification\": \"unverified-version\"") != std::string::npos);
        REQUIRE(manifest.find("\"sha256\": \"" + observed + "\"") != std::string::npos);
        REQUIRE(manifest.find("\"version_source\": \"env override\"") != std::string::npos);
    }
    SECTION("$PULP_HOME/tool-overrides.json") {
        VerifiedToolFixture fx("override-file");
        fx.tool.binary_sources[current_platform_key()].sha256 = fx.publish("1.2.3", "pin\n");
        auto observed = fx.publish("3.1.0", "chosen\n");
        write_file(fx.tmp.path / "home" / "tool-overrides.json",
                   "{\"overrides\": {\"override-file\": \"3.1.0\"}}\n");

        auto result = install_binary_tool(fx.tool, /*force=*/true);
        INFO(result.error);
        REQUIRE(result.ok);
        REQUIRE(result.installed_version == "3.1.0");
        REQUIRE(result.verification == "unverified-version");
        REQUIRE(result.sha256 == observed);
        REQUIRE(fs::exists(fx.installed("3.1.0")));
    }
}

TEST_CASE("an override on a fixed-build source is refused, never mislabelled",
          "[cli][tool-registry][install][sha256][override]") {
    VerifiedToolFixture fx("fixed-source");
    // One fixed asset, no ${version} in the URL: the pinned build only.
    auto digest = fx.publish("1.2.3", "pinned\n");
    auto& source = fx.tool.binary_sources[current_platform_key()];
    source.url_template = "file://" + fx.assets.generic_string() + "/fixed-source-1.2.3.tar.gz";
    source.sha256 = digest;
    ScopedEnv version{"PULP_TOOL_FIXED_SOURCE_VERSION", "2.0.0"};

    auto result = install_binary_tool(fx.tool, /*force=*/true);
    REQUIRE_FALSE(result.ok);
    for (const std::string& needle :
         {std::string("fixed-source 2.0.0 (env override)"), current_platform_key(),
          std::string("serves one fixed build, fixed-source 1.2.3"),
          std::string("Fix: unset PULP_TOOL_FIXED_SOURCE_VERSION to use 1.2.3")}) {
        INFO(result.error);
        REQUIRE(result.error.find(needle) != std::string::npos);
    }
    // `pulp tool update` cannot clear an env override, so it is not the advice.
    REQUIRE(result.error.find("pulp tool update") == std::string::npos);
    REQUIRE_FALSE(fs::exists(fx.installed("2.0.0")));
    REQUIRE_FALSE(fs::exists(fx.installed("1.2.3")));

    // A saved override is dropped with `pulp tool update`.
    version.set("");
    write_file(fx.tmp.path / "home" / "tool-overrides.json",
               "{\"overrides\": {\"fixed-source\": \"2.0.0\"}}\n");
    auto saved = install_binary_tool(fx.tool, /*force=*/true);
    REQUIRE_FALSE(saved.ok);
    INFO(saved.error);
    REQUIRE(saved.error.find("fixed-source 2.0.0 (user override)") != std::string::npos);
    REQUIRE(saved.error.find("Fix: run `pulp tool update fixed-source` to drop the saved "
                             "override to use 1.2.3") != std::string::npos);
    REQUIRE(saved.error.find("unset PULP_TOOL") == std::string::npos);
    fs::remove(fx.tmp.path / "home" / "tool-overrides.json");

#ifndef _WIN32
    // The same fixed source still installs its pin, verified.
    auto pinned = install_binary_tool(fx.tool, /*force=*/true);
    INFO(pinned.error);
    REQUIRE(pinned.ok);
    REQUIRE(pinned.verification == "sha256-verified");
#endif
}

TEST_CASE("the installed-version check compares the manifest version exactly",
          "[cli][tool-registry][install][override]") {
#ifdef _WIN32
    SKIP("downloads through curl file:// on Unix hosts");
#endif
    VerifiedToolFixture fx("exact-version");
    // An installed pin whose manifest digest and path contain the digit 7.
    auto existing = fx.installed("1.2.3");
    write_file(existing, "pinned\n");
    write_file(existing.parent_path() / "manifest.json",
               "{\n  \"tool_id\": \"exact-version\",\n  \"version\": \"1.2.3\",\n"
               "  \"sha256\": \"" +
                   std::string(64, '7') + "\"\n}\n");
    fx.publish("7", "seven\n");
    ScopedEnv version{"PULP_TOOL_EXACT_VERSION_VERSION", "7"};

    auto result = install_binary_tool(fx.tool, /*force=*/false);
    INFO(result.error);
    REQUIRE(result.ok);
    REQUIRE(result.installed_version == "7");
    REQUIRE(result.verification == "unverified-version"); // reinstalled, not cached
    REQUIRE(read_file(fx.installed("7")) == "seven\n");
}

TEST_CASE("an override naming the pinned version is still verified",
          "[cli][tool-registry][install][sha256][override]") {
#ifdef _WIN32
    SKIP("downloads through curl file:// on Unix hosts");
#endif
    VerifiedToolFixture fx("override-same");
    fx.publish("1.2.3", "tampered\n");
    fx.tool.binary_sources[current_platform_key()].sha256 = std::string(64, 'b');
    ScopedEnv version{"PULP_TOOL_OVERRIDE_SAME_VERSION", "1.2.3"};
    auto result = install_binary_tool(fx.tool, /*force=*/true);
    REQUIRE_FALSE(result.ok);
    REQUIRE(result.error.find("SHA-256 mismatch") != std::string::npos);
}

TEST_CASE("active tool version follows env, then overrides file, then registry pin",
          "[cli][tool-registry][override]") {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path};
    auto tool = binary_tool("precedence-tool");
    REQUIRE(tool_version_env_var("audio-quality-lab") == "PULP_TOOL_AUDIO_QUALITY_LAB_VERSION");

    auto pin = resolve_active_tool_version(tool);
    REQUIRE(pin.version == "1.2.3");
    REQUIRE(pin.source == "registry pin");

    write_file(tmp.path / "tool-overrides.json",
               "{\"overrides\": {\"precedence-tool\": \"1.5.0\", \"other\": \"9\"}}\n");
    auto file = resolve_active_tool_version(tool);
    REQUIRE(file.version == "1.5.0");
    REQUIRE(file.source == "user override");

    ScopedEnv env{"PULP_TOOL_PRECEDENCE_TOOL_VERSION", "2.0.0"};
    auto from_env = resolve_active_tool_version(tool);
    REQUIRE(from_env.version == "2.0.0");
    REQUIRE(from_env.source == "env override");

    env.set("");
    REQUIRE(resolve_active_tool_version(tool).version == "1.5.0");
    write_file(tmp.path / "tool-overrides.json", "not json");
    REQUIRE(resolve_active_tool_version(tool).source == "registry pin");
}

TEST_CASE("install_binary_tool refuses a version that is not a release version",
          "[cli][tool-registry][install][override]") {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path};
    auto tool = binary_tool("unsafe-version");
    ScopedEnv env{"PULP_TOOL_UNSAFE_VERSION_VERSION", "../../escape"};
    auto result = install_binary_tool(tool, /*force=*/true);
    REQUIRE_FALSE(result.ok);
    REQUIRE(result.error.find("is not a valid release version") != std::string::npos);
    REQUIRE_FALSE(fs::exists(tmp.path / "escape"));
}

TEST_CASE("tool registry coverage preserves platform sources and home helpers",
          "[cli][tool-registry]") {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "custom-home"};

    REQUIRE(tools_install_home() == tmp.path / "custom-home");
    REQUIRE(tools_dir() == tmp.path / "custom-home" / "tools");
    REQUIRE_FALSE(current_platform_key().empty());
    REQUIRE(current_platform_key() != "unknown");

    write_file(tmp.path / "multi-source.json", R"({
  "schema_version": 7,
  "tools": {
    "multi-source": {
      "display_name": "Multi Source",
      "requires_tools": ["uv", "cmake"],
      "binary_sources": {
        "macOS-arm64": {
          "url_template": "https://example.invalid/mac-${version}.zip",
          "archive_format": "zip",
          "binary_name": "multi-mac"
        },
        "Linux-x64": {
          "url_template": "https://example.invalid/linux-${version}.tar.xz",
          "archive_format": "tar.xz",
          "binary_name": "multi-linux"
        }
      }
    }
  }
}
)");

    auto loaded = load_tool_registry(tmp.path / "multi-source.json");
    REQUIRE(loaded.error.empty());
    REQUIRE(loaded.registry.schema_version == 7);
    const auto& tool = loaded.registry.tools.at("multi-source");
    REQUIRE(tool.requires_tools == std::vector<std::string>{"uv", "cmake"});
    REQUIRE(tool.managed_by_pulp);
    REQUIRE_FALSE(tool.bundleable);
    REQUIRE(tool.binary_sources.size() == 2);
    REQUIRE(tool.binary_sources.at("macOS-arm64").archive_format == "zip");
    REQUIRE(tool.binary_sources.at("Linux-x64").archive_format == "tar.xz");
}

TEST_CASE("tool lookup prefers pulp-managed binaries and python wrappers",
          "[cli][tool-registry][locate][issue-643]") {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "home"};

    auto managed = binary_tool("managed-fixture", "managed-bin");
    auto managed_path = managed_binary_path(tools_install_home(), managed.id, "1.2.3", "managed-bin");
    touch_file(managed_path);

    auto located = locate_tool(managed);
    REQUIRE(located.found);
    REQUIRE(located.source == "pulp-managed");
    REQUIRE(located.path == managed_path);

    auto default_name = binary_tool("default-name-fixture");
    auto default_path = managed_binary_path(tools_install_home(), default_name.id, "1.2.3", default_name.id);
    touch_file(default_path);
    auto located_default = locate_tool(default_name);
    REQUIRE(located_default.found);
    REQUIRE(located_default.path == default_path);

    ToolDescriptor py;
    py.id = "python-fixture";
    py.install_method = "python_pip";
#ifdef _WIN32
    auto wrapper = tools_install_home() / "tools" / "python-envs" / py.id / "run.bat";
#else
    auto wrapper = tools_install_home() / "tools" / "python-envs" / py.id / "run.sh";
#endif
    touch_file(wrapper);

    auto located_py = locate_tool(py);
    REQUIRE(located_py.found);
    REQUIRE(located_py.source == "pulp-managed");
    REQUIRE(located_py.path == wrapper);

    ToolDescriptor npm;
    npm.id = "npm-fixture";
    npm.install_method = "npm_package";
#ifdef _WIN32
    auto npm_wrapper = tools_install_home() / "tools" / "npm-packages" / npm.id / "run.bat";
#else
    auto npm_wrapper = tools_install_home() / "tools" / "npm-packages" / npm.id / "run.sh";
#endif
    touch_file(npm_wrapper);
    auto located_npm = locate_tool(npm);
    REQUIRE(located_npm.found);
    REQUIRE(located_npm.source == "pulp-managed");
    REQUIRE(located_npm.path == npm_wrapper);

    auto missing = binary_tool("pulp-tool-registry-missing-binary-xyz");
    auto located_missing = locate_tool(missing);
    REQUIRE_FALSE(located_missing.found);
    REQUIRE(located_missing.source == "not-found");

    ToolDescriptor system_shell;
    system_shell.id = system_shell_tool_id();
    auto located_system = locate_tool(system_shell);
    REQUIRE(located_system.found);
    REQUIRE(located_system.source == "system-path");
    REQUIRE_FALSE(located_system.path.empty());
}

TEST_CASE("tool install helpers have deterministic local exits",
          "[cli][tool-registry][install][issue-643]") {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "home"};

    auto existing = binary_tool("cached-tool", "cached-bin");
    auto cached_path = managed_binary_path(tools_install_home(), existing.id, existing.pinned_version, "cached-bin");
    touch_file(cached_path);
    write_file(cached_path.parent_path() / "manifest.json",
               "{\"version\":\"1.2.3\",\"tool_id\":\"cached-tool\"}\n");

    auto cached = install_binary_tool(existing, /*force=*/false);
    REQUIRE(cached.ok);
    REQUIRE(cached.binary_path == cached_path);
    REQUIRE(cached.installed_version == existing.pinned_version);

    ToolDescriptor cached_without_manifest = binary_tool("cached-no-manifest");
    auto no_manifest_path = managed_binary_path(tools_install_home(),
                                                cached_without_manifest.id,
                                                cached_without_manifest.pinned_version,
                                                cached_without_manifest.id);
    touch_file(no_manifest_path);
    auto no_manifest = install_binary_tool(cached_without_manifest, /*force=*/false);
    REQUIRE(no_manifest.ok);
    REQUIRE(no_manifest.binary_path == no_manifest_path);

    ToolDescriptor stale_manifest;
    stale_manifest.id = "stale-manifest-tool";
    stale_manifest.display_name = "Stale Manifest Tool";
    stale_manifest.install_method = "binary_download";
    stale_manifest.pinned_version = "2.0.0";
    auto stale_path = managed_binary_path(tools_install_home(), stale_manifest.id,
                                          stale_manifest.pinned_version,
                                          stale_manifest.id);
    touch_file(stale_path);
    write_file(stale_path.parent_path() / "manifest.json",
               "{\"version\":\"1.0.0\",\"tool_id\":\"stale-manifest-tool\"}\n");
    auto stale = install_binary_tool(stale_manifest, /*force=*/false);
    REQUIRE_FALSE(stale.ok);
    REQUIRE(stale.error.find(std::string("is not available for ") + current_platform_key()) !=
            std::string::npos);

    ToolDescriptor unavailable;
    unavailable.id = "unavailable-tool";
    unavailable.display_name = "Unavailable Tool";
    unavailable.install_method = "binary_download";
    unavailable.pinned_version = "9.9.9";
    auto unavailable_result = install_binary_tool(unavailable, /*force=*/true);
    REQUIRE_FALSE(unavailable_result.ok);
    REQUIRE(unavailable_result.error.find(std::string("is not available for ") +
                                          current_platform_key()) !=
            std::string::npos);

    ToolRegistry missing_uv;
    ToolDescriptor py;
    py.id = "py-tool";
    py.display_name = "Python Tool";
    py.install_method = "python_pip";
    py.pip_package = "py_tool";
    py.pinned_version = "1.0.0";
    auto no_uv = install_python_tool(py, missing_uv, fs::path{}, /*force=*/false);
    REQUIRE_FALSE(no_uv.ok);
    REQUIRE(no_uv.error == "UV not found in tool registry");

    ToolRegistry with_uv;
    auto uv = binary_tool("uv", "uv-bin");
    with_uv.tools["uv"] = uv;
    touch_file(managed_binary_path(tools_install_home(), "uv", "1.2.3", "uv-bin"));

    auto venv_dir = tools_install_home() / "tools" / "python-envs" / py.id;
    fs::create_directories(venv_dir / ".venv");
#ifdef _WIN32
    auto wrapper = venv_dir / "run.bat";
#else
    auto wrapper = venv_dir / "run.sh";
#endif
    touch_file(wrapper);
    write_file(venv_dir / "manifest.json",
               "{\"tool_id\":\"py-tool\",\"version\":\"1.0.0\"}\n");
    write_file(venv_dir / ".venv" / ".pulp-install-complete",
               "version=1.0.0\n");

    auto existing_py = install_python_tool(py, with_uv, fs::path{}, /*force=*/false);
    REQUIRE(existing_py.ok);
    REQUIRE(existing_py.binary_path == wrapper);
    REQUIRE(existing_py.installed_version == py.pinned_version);

    const auto stale_package_bytes = venv_dir / ".venv" / "stale-package-bytes";
    touch_file(stale_package_bytes);
    py.pinned_version = "1.0.1";
    auto stale_py = install_python_tool(py, with_uv, fs::path{}, /*force=*/false);
    REQUIRE_FALSE(stale_py.ok);  // attempted reinstall; never reported stale venv as 1.0.1
    REQUIRE(stale_py.installed_version.empty());
    REQUIRE(fs::exists(stale_package_bytes));  // failed replacement rolls back
    REQUIRE(read_file(wrapper) == "fixture\n");

    const auto rollback_dir = venv_dir / ".venv.rollback";
    fs::rename(venv_dir / ".venv", rollback_dir);
    const auto interrupted_bytes = venv_dir / ".venv" / "partial-install";
    touch_file(interrupted_bytes);
    auto interrupted_py = install_python_tool(
        py, with_uv, fs::path{}, /*force=*/false);
    REQUIRE_FALSE(interrupted_py.ok);
    REQUIRE(fs::exists(stale_package_bytes));
    REQUIRE_FALSE(fs::exists(interrupted_bytes));
    REQUIRE_FALSE(fs::exists(rollback_dir));

    // A current-looking outer manifest must not certify restored old bytes.
    // The in-environment completion marker remains bound to 1.0.0.
    write_file(venv_dir / "manifest.json",
               "{\"tool_id\":\"py-tool\",\"version\":\"1.0.1\"}\n");
    auto false_certificate = install_python_tool(
        py, with_uv, fs::path{}, /*force=*/false);
    REQUIRE_FALSE(false_certificate.ok);
    REQUIRE(fs::exists(stale_package_bytes));

    ToolRegistry uv_unavailable;
    ToolDescriptor uv_without_source;
    uv_without_source.id = "uv";
    uv_without_source.display_name = "UV";
    uv_without_source.install_method = "binary_download";
    uv_without_source.pinned_version = "9.9.9";
    uv_unavailable.tools["uv"] = uv_without_source;
    {
        ScopedEnv path{"PATH", tmp.path / "empty-path"};
        ScopedOutput output;
        auto uv_bootstrap_failed = install_python_tool(py, uv_unavailable, fs::path{}, /*force=*/false);
        REQUIRE_FALSE(uv_bootstrap_failed.ok);
        REQUIRE(output.out.str().find("Installing UV") != std::string::npos);
        REQUIRE(uv_bootstrap_failed.error.find("Failed to install UV: UV is not available for ") ==
                0);
    }

    fs::create_directories(venv_dir / ".venv");
    fs::remove(wrapper);
    auto missing_wrapper = install_python_tool(py, with_uv, fs::path{}, /*force=*/false);
    REQUIRE_FALSE(missing_wrapper.ok);
    REQUIRE(missing_wrapper.binary_path == wrapper);
    REQUIRE(missing_wrapper.installed_version.empty());

    ToolDescriptor npm;
    npm.id = "npm-tool";
    npm.display_name = "npm Tool";
    npm.install_method = "npm_package";
    npm.npm_package_root = "tools/local-ci";
    npm.npm_default_script = "smoke-video-proof";
    npm.pinned_version = "0.0.0";
#ifdef _WIN32
    auto npm_wrapper = tools_install_home() / "tools" / "npm-packages" / npm.id / "run.bat";
#else
    auto npm_wrapper = tools_install_home() / "tools" / "npm-packages" / npm.id / "run.sh";
#endif
    touch_file(npm_wrapper);
    auto cached_npm = install_npm_tool(npm, tmp.path / "repo" / "tools" / "packages" / "tool-registry.json", /*force=*/false);
    REQUIRE(cached_npm.ok);
    REQUIRE(cached_npm.binary_path == npm_wrapper);
    REQUIRE(cached_npm.installed_version == npm.pinned_version);

#ifndef _WIN32
    auto fake_bin = tmp.path / "fake-bin";
    auto fake_npm = fake_bin / "npm";
    write_file(fake_npm, "#!/bin/sh\nexit 0\n");
    auto fake_python = fake_bin / "python3";
    write_file(fake_python, "#!/bin/sh\nexec /usr/bin/python3 \"$@\"\n");
    fs::permissions(fake_npm,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add);
    fs::permissions(fake_python,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add);
    auto repo = tmp.path / "repo";
    write_file(repo / "tools" / "local-ci" / "package.json",
               "{\"scripts\":{\"smoke-video-proof\":\"node smoke.mjs\"}}\n");
    write_file(repo / "tools" / "packages" / "tool-registry.json", "{}\n");
    ScopedEnv path{"PATH", fs::path(fake_bin.string() + ":/usr/bin:/bin:/usr/local/bin")};
    auto fresh_npm = npm;
    fresh_npm.id = "fresh-npm-tool";
    auto installed_npm = install_npm_tool(
        fresh_npm,
        repo / "tools" / "packages" / "tool-registry.json",
        /*force=*/true);
    REQUIRE(installed_npm.ok);
    REQUIRE(fs::exists(installed_npm.binary_path));
    const auto wrapper_text = read_file(installed_npm.binary_path);
    REQUIRE(wrapper_text.find("smoke-video-proof") != std::string::npos);
    const auto manifest_text =
        read_file(installed_npm.binary_path.parent_path() / "manifest.json");
    REQUIRE(manifest_text.find("\"method\": \"npm_package\"") != std::string::npos);
    REQUIRE(manifest_text.find((repo / "tools" / "local-ci").string()) != std::string::npos);

    auto artifact_repo = tmp.path / "artifact-repo";
    auto artifact_registry = artifact_repo / "tools" / "packages" / "tool-registry.json";
    write_file(artifact_registry, "{}\n");
    write_file(artifact_repo / "tools" / "local-ci" / "pack_video_proof_tool.py",
               "import sys\nprint('{\"ok\": true}')\nsys.exit(0)\n");
    auto zip_path = tmp.path / "video-proof-artifact.zip";
    create_zip_with_python(
        zip_path,
        {
            {"tools/local-ci/package.json",
             "{\"scripts\":{\"smoke-video-proof\":\"node smoke.mjs\"}}\n"},
            {"tools/local-ci/package-lock.json", "{\"lockfileVersion\":3}\n"},
            {"tools/local-ci/scripts/smoke-video-proof.mjs", "console.log('ok')\n"},
        });
    auto manifest_path = tmp.path / "video-proof-artifact.manifest.json";
    write_file(manifest_path,
               std::string("{\n") +
                   "  \"schema\": \"pulp.video-proof-tool-package.v1\",\n" +
                   "  \"tool_id\": \"artifact-npm-tool\",\n" +
                   "  \"distribution_lane\": \"tool_addon\",\n" +
                   "  \"package_format\": \"not_pulp_add\",\n" +
                   "  \"artifact\": {\"path\": \"" + quote_json(zip_path.string()) + "\"}\n" +
                   "}\n");
    auto artifact_npm = npm;
    artifact_npm.id = "artifact-npm-tool";
    artifact_npm.artifact_verify_command =
        "python3 tools/local-ci/pack_video_proof_tool.py --verify <manifest> --json";
    auto installed_artifact = install_npm_tool(
        artifact_npm,
        artifact_registry,
        /*force=*/true,
        manifest_path);
    INFO(installed_artifact.error);
    REQUIRE(installed_artifact.ok);
    const auto artifact_manifest_text =
        read_file(installed_artifact.binary_path.parent_path() / "manifest.json");
    REQUIRE(artifact_manifest_text.find("\"method\": \"npm_package_artifact\"") != std::string::npos);
    REQUIRE(artifact_manifest_text.find("\"artifact_manifest\":") != std::string::npos);
    REQUIRE(artifact_manifest_text.find("\"artifact_path\":") != std::string::npos);
    REQUIRE(artifact_manifest_text.find("artifact-npm-tool") != std::string::npos);
    REQUIRE(artifact_manifest_text.find("tools/npm-packages/artifact-npm-tool/package") != std::string::npos);
    REQUIRE(artifact_manifest_text.find("pulp-video-proof-tool-artifact") == std::string::npos);
    REQUIRE(fs::exists(installed_artifact.binary_path.parent_path() / "package" / "package.json"));
#endif
}

TEST_CASE("tool install all succeeds with cached binary and python tools",
          "[cli][tool-registry][install]") {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "home"};
    fs::create_directories(tmp.path / "repo" / "tools" / "packages");
    ScopedCurrentPath cwd{tmp.path / "repo"};

    const auto platform = current_platform_key();
    std::string registry_json = R"({
  "schema_version": 1,
  "tools": {
    "cached-bin": {
      "display_name": "Cached Binary",
      "description": "Already cached binary",
      "install_method": "binary_download",
      "pinned_version": "1.0.0",
      "binary_sources": {
        "__PLATFORM__": {
          "url_template": "https://example.invalid/cached-${version}.zip",
          "archive_format": "zip",
          "binary_name": "cached-bin"
        }
      }
    },
    "cached-py": {
      "display_name": "Cached Python",
      "description": "Already cached Python wrapper",
      "install_method": "python_pip",
      "pip_package": "cached_py",
      "pinned_version": "2.0.0"
    },
    "uv": {
      "display_name": "UV",
      "description": "Cached UV",
      "install_method": "binary_download",
      "pinned_version": "3.0.0",
      "binary_sources": {
        "__PLATFORM__": {
          "url_template": "https://example.invalid/uv-${version}.zip",
          "archive_format": "zip",
          "binary_name": "uv"
        }
      }
    }
  }
}
)";
    for (auto pos = registry_json.find("__PLATFORM__");
         pos != std::string::npos;
         pos = registry_json.find("__PLATFORM__", pos + platform.size())) {
        registry_json.replace(pos, std::string("__PLATFORM__").size(), platform);
    }
    write_file(tmp.path / "repo" / "tools" / "packages" / "tool-registry.json",
               registry_json);

    auto cached_bin = managed_binary_path(tools_install_home(), "cached-bin", "1.0.0", "cached-bin");
    touch_file(cached_bin);
    write_file(cached_bin.parent_path() / "manifest.json",
               "{\"version\":\"1.0.0\",\"tool_id\":\"cached-bin\"}\n");

    auto uv_bin = managed_binary_path(tools_install_home(), "uv", "3.0.0", "uv");
    touch_file(uv_bin);
    write_file(uv_bin.parent_path() / "manifest.json",
               "{\"version\":\"3.0.0\",\"tool_id\":\"uv\"}\n");

    auto py_dir = tools_install_home() / "tools" / "python-envs" / "cached-py";
    fs::create_directories(py_dir / ".venv");
#ifdef _WIN32
    touch_file(py_dir / "run.bat");
#else
    touch_file(py_dir / "run.sh");
#endif
    write_file(py_dir / "manifest.json",
               "{\"tool_id\":\"cached-py\",\"version\":\"2.0.0\"}\n");
    write_file(py_dir / ".venv" / ".pulp-install-complete",
               "version=2.0.0\n");

    ScopedOutput output;
    REQUIRE(cmd_tool({"install", "--all"}) == 0);
    REQUIRE(output.out.str().find("Installed Cached Binary 1.0.0") != std::string::npos);
    REQUIRE(output.out.str().find("Installed Cached Python 2.0.0") != std::string::npos);
    REQUIRE(output.out.str().find("Installed UV 3.0.0") != std::string::npos);
}

TEST_CASE("explicit-only tool is skipped by install all but named install works",
          "[cli][tool-registry][install]") {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "home"};
    fs::create_directories(tmp.path / "repo" / "tools" / "packages");
    ScopedCurrentPath cwd{tmp.path / "repo"};

    const auto platform = current_platform_key();
    write_file(
        tmp.path / "repo" / "tools" / "packages" / "tool-registry.json",
        std::string(R"({
  "schema_version": 1,
  "tools": {
    "named-only": {
      "display_name": "Named Only",
      "description": "Must require an explicit name",
      "install_method": "binary_download",
      "pinned_version": "1.0.0",
      "explicit_install_only": true,
      "binary_sources": {
        ")") + platform + R"(": {
          "url_template": "https://example.invalid/named-only-${version}.zip",
          "archive_format": "zip",
          "binary_name": "named-only"
        }
      }
    }
  }
}
)");
    const auto binary = managed_binary_path(
        tools_install_home(), "named-only", "1.0.0", "named-only");
    touch_file(binary);
    write_file(
        binary.parent_path() / "manifest.json",
        "{\"version\":\"1.0.0\",\"tool_id\":\"named-only\"}\n");

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"install", "--all"}) == 0);
        CHECK(output.out.str().find("Named Only") == std::string::npos);
        CHECK(output.err.str().empty());
    }
    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"install", "named-only"}) == 0);
        CHECK(output.out.str().find("Installed Named Only 1.0.0")
              != std::string::npos);
        CHECK(output.err.str().empty());
    }
}

TEST_CASE("tool uninstall removes managed binary and python tool roots",
          "[cli][tool-registry][uninstall][issue-643]") {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "home"};

    auto binary_root = tools_install_home() / "tools" / "binary-tool";
    touch_file(binary_root / "1.0.0" / "binary-tool");
    REQUIRE(uninstall_tool("binary-tool"));
    REQUIRE_FALSE(fs::exists(binary_root));

    auto py_root = tools_install_home() / "tools" / "python-envs" / "py-tool";
    touch_file(py_root / "run.sh");
    REQUIRE(uninstall_tool("py-tool"));
    REQUIRE_FALSE(fs::exists(py_root));

    auto npm_root = tools_install_home() / "tools" / "npm-packages" / "npm-tool";
    touch_file(npm_root / "run.sh");
    REQUIRE(uninstall_tool("npm-tool"));
    REQUIRE_FALSE(fs::exists(npm_root));

    REQUIRE_FALSE(uninstall_tool("missing-tool"));
}

TEST_CASE("tool command handles local list path doctor and error branches",
          "[cli][tool-registry][command][issue-643]") {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "home"};
    fs::create_directories(tmp.path / "repo" / "tools" / "packages");
    ScopedCurrentPath cwd{tmp.path / "repo"};

    const auto platform = current_platform_key();
    write_file(tmp.path / "repo" / "tools" / "packages" / "tool-registry.json",
               std::string(R"({
  "schema_version": 1,
  "tools": {
    "managed-cmd": {
      "display_name": "Managed Command",
      "description": "Already installed fixture",
      "install_method": "binary_download",
      "pinned_version": "1.0.0",
      "binary_sources": {
        ")") + quote_json(platform) + R"(": {
          "url_template": "https://example.invalid/managed-${version}.zip",
          "archive_format": "zip",
          "binary_name": "managed-cmd-bin"
        }
      }
    },
    "unavailable-cmd": {
      "display_name": "Unavailable Command",
      "description": "No source fixture",
      "install_method": "binary_download",
      "pinned_version": "1.0.0"
    },
    "video-proof": {
      "display_name": "Video Proof",
      "description": "npm package fixture",
      "install_method": "npm_package",
      "npm_package_root": "tools/local-ci",
      "npm_default_script": "smoke-video-proof",
      "pinned_version": "0.0.0",
      "install_scope": "machine",
      "distribution_lane": "tool_addon",
      "package_format": "not_pulp_add",
      "artifact_status": "source_tree_iteration",
      "artifact_policy": "Keep video proof tooling outside projects.",
      "artifact_pack_command": "python3 tools/local-ci/pack_video_proof_tool.py --json",
      "artifact_pack_npm_script": "npm --prefix tools/local-ci run pack-video-proof-tool -- --json",
      "artifact_verify_command": "python3 tools/local-ci/pack_video_proof_tool.py --verify <manifest> --json",
      "artifact_manifest_schema": "pulp.video-proof-tool-package.v1"
    }
  }
}
)");
    auto managed_path = managed_binary_path(tools_install_home(), "managed-cmd", "1.0.0",
                                            "managed-cmd-bin");
    touch_file(managed_path);

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({}) == 0);
        REQUIRE(output.out.str().find("Usage: pulp tool") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"list"}) == 0);
        REQUIRE(output.out.str().find("managed-cmd") != std::string::npos);
        REQUIRE(output.out.str().find("unavailable-cmd") != std::string::npos);
        REQUIRE(output.out.str().find("video-proof") != std::string::npos);
        REQUIRE(output.out.str().find("available") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"info", "video-proof", "--json"}) == 0);
        REQUIRE(output.out.str().find("\"id\":\"video-proof\"") != std::string::npos);
        REQUIRE(output.out.str().find("\"install_scope\":\"machine\"") != std::string::npos);
        REQUIRE(output.out.str().find("\"distribution_lane\":\"tool_addon\"") != std::string::npos);
        REQUIRE(output.out.str().find("\"package_format\":\"not_pulp_add\"") != std::string::npos);
        REQUIRE(output.out.str().find("\"artifact_status\":\"source_tree_iteration\"") != std::string::npos);
        REQUIRE(output.out.str().find("\"artifact_pack_command\":\"python3 tools/local-ci/pack_video_proof_tool.py --json\"") != std::string::npos);
        REQUIRE(output.out.str().find("\"artifact_pack_npm_script\":\"npm --prefix tools/local-ci run pack-video-proof-tool -- --json\"") != std::string::npos);
        REQUIRE(output.out.str().find("\"artifact_verify_command\":\"python3 tools/local-ci/pack_video_proof_tool.py --verify <manifest> --json\"") != std::string::npos);
        REQUIRE(output.out.str().find("\"artifact_manifest_schema\":\"pulp.video-proof-tool-package.v1\"") != std::string::npos);
        REQUIRE(output.out.str().find("\"installed\":false") != std::string::npos);
    }

    {
        // Text (non-JSON) info path renders the descriptor fields.
        ScopedOutput output;
        REQUIRE(cmd_tool({"info", "video-proof"}) == 0);
        const auto text = output.out.str();
        REQUIRE(text.find("Install method: npm_package") != std::string::npos);
        REQUIRE(text.find("Install scope: machine") != std::string::npos);
        REQUIRE(text.find("Distribution lane: tool_addon") != std::string::npos);
        REQUIRE(text.find("Package format: not_pulp_add") != std::string::npos);
        REQUIRE(text.find("Artifact manifest schema: pulp.video-proof-tool-package.v1") != std::string::npos);
        REQUIRE(text.find("Installed: no") != std::string::npos);
    }

    {
        // Install with a missing artifact manifest fails at the existence check.
        ScopedOutput output;
        const auto missing = (tmp.path / "no-such-manifest.json").string();
        REQUIRE(cmd_tool({"install", "video-proof", "--artifact-manifest", missing}) == 1);
        REQUIRE(output.err.str().find("artifact manifest not found") != std::string::npos);
    }

    {
        // Install with an existing manifest whose verifier script is absent (the
        // temp repo has no tools/local-ci/pack_video_proof_tool.py) fails in the
        // artifact verifier.
        ScopedOutput output;
        const auto manifest = tmp.path / "artifact-manifest.json";
        write_file(manifest, "{}");
        REQUIRE(cmd_tool({"install", "video-proof", "--artifact-manifest", manifest.string()}) == 1);
        REQUIRE(output.err.str().find("artifact verifier script not found") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"info", "missing-cmd"}) == 1);
        REQUIRE(output.err.str().find("Tool 'missing-cmd' not found") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"path", "managed-cmd"}) == 0);
        REQUIRE(output.out.str().find(managed_path.string()) != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"path", "unavailable-cmd"}) == 1);
        REQUIRE(output.err.str().find("unavailable-cmd not installed") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"path", "missing-cmd"}) == 1);
        REQUIRE(output.err.str().find("Tool 'missing-cmd' not found") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"doctor"}) == 1);
        REQUIRE(output.out.str().find("Managed Command") != std::string::npos);
        REQUIRE(output.out.str().find("Video Proof") != std::string::npos);
        REQUIRE(output.out.str().find("pulp tool install video-proof") != std::string::npos);
        REQUIRE(output.out.str().find(std::string("not available for ") + platform) !=
                std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"doctor", "video-proof"}) == 1);
        REQUIRE(output.out.str().find("Video Proof") != std::string::npos);
        REQUIRE(output.out.str().find("pulp tool install video-proof") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"doctor", "--run"}) == 1);
        REQUIRE(output.err.str().find("Usage: pulp tool doctor") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"install"}) == 1);
        REQUIRE(output.err.str().find("Usage: pulp tool install") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"install", "missing-cmd"}) == 1);
        REQUIRE(output.err.str().find("Tool 'missing-cmd' not found") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"install", "managed-cmd", "--artifact-manifest", "video-proof.manifest.json"}) == 1);
        REQUIRE(output.err.str().find("--artifact-manifest is only valid with npm_package tools") !=
                std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"run"}) == 1);
        REQUIRE(output.err.str().find("Usage: pulp tool run") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"run", "missing-cmd"}) == 1);
        REQUIRE(output.err.str().find("Tool 'missing-cmd' not found") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"run", "unavailable-cmd"}) == 1);
        REQUIRE(output.err.str().find("unavailable-cmd not installed") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"uninstall", "managed-cmd"}) == 0);
        REQUIRE(output.out.str().find("Uninstalled managed-cmd") != std::string::npos);
    }
    REQUIRE_FALSE(fs::exists(tools_install_home() / "tools" / "managed-cmd"));

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"uninstall", "managed-cmd"}) == 1);
        REQUIRE(output.err.str().find("managed-cmd is not installed") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"unknown"}) == 1);
        REQUIRE(output.err.str().find("Unknown tool subcommand: unknown") != std::string::npos);
    }
}

TEST_CASE("tool command reports and runs system path tools",
          "[cli][tool-registry][command][issue-643]") {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "home"};
    fs::create_directories(tmp.path / "repo" / "tools" / "packages");
    ScopedCurrentPath cwd{tmp.path / "repo"};

    const auto shell_id = system_shell_tool_id();
    write_file(tmp.path / "repo" / "tools" / "packages" / "tool-registry.json",
               std::string(R"({
  "schema_version": 1,
  "tools": {
    ")") + quote_json(shell_id) + R"(": {
      "display_name": "System Shell",
      "description": "Known shell on PATH",
      "install_method": "binary_download",
      "pinned_version": "1.0.0"
    }
  }
}
)");

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"list"}) == 0);
        REQUIRE(output.out.str().find("system (") != std::string::npos);
        REQUIRE(output.out.str().find(shell_id) != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"path", shell_id}) == 0);
        REQUIRE(output.out.str().find(shell_id) != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"doctor"}) == 0);
        REQUIRE(output.out.str().find("System Shell") != std::string::npos);
        REQUIRE(output.out.str().find("system-path") != std::string::npos);
    }

    {
        ScopedOutput output;
#ifdef _WIN32
        REQUIRE(cmd_tool({"run", shell_id, "/c",
                          "echo tool-system-out&& echo tool-system-err 1>&2&& exit /b 7"}) == 7);
#else
        REQUIRE(cmd_tool({"run", shell_id, "-c",
                          "printf tool-system-out; printf tool-system-err >&2; exit 7"}) == 7);
#endif
        REQUIRE(output.out.str().find("tool-system-out") != std::string::npos);
        REQUIRE(output.err.str().find("tool-system-err") != std::string::npos);
    }
}

TEST_CASE("tool command installs npm package tools through the registry",
          "[cli][tool-registry][npm][video-proof]") {
#ifdef _WIN32
    SUCCEED("npm package install dispatch is covered on POSIX in this test.");
#else
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "home"};
    auto repo = tmp.path / "repo";
    fs::create_directories(repo / "tools" / "packages");
    ScopedCurrentPath cwd{repo};

    write_file(repo / "tools" / "local-ci" / "package.json",
               "{\"scripts\":{\"smoke-video-proof\":\"node smoke.mjs\"}}\n");
    write_file(repo / "tools" / "packages" / "tool-registry.json", R"({
  "schema_version": 1,
  "tools": {
    "video-proof": {
      "display_name": "Video Proof",
      "description": "npm package fixture",
      "install_method": "npm_package",
      "npm_package_root": "tools/local-ci",
      "npm_default_script": "smoke-video-proof",
      "pinned_version": "0.0.0",
      "artifact_pack_command": "python3 tools/local-ci/pack_video_proof_tool.py --json",
      "artifact_pack_npm_script": "npm --prefix tools/local-ci run pack-video-proof-tool -- --json",
      "artifact_verify_command": "python3 tools/local-ci/pack_video_proof_tool.py --verify <manifest> --json",
      "artifact_manifest_schema": "pulp.video-proof-tool-package.v1"
    }
  }
}
)");

    auto fake_bin = tmp.path / "fake-bin";
    auto fake_npm = fake_bin / "npm";
    write_file(fake_npm, "#!/bin/sh\nexit 0\n");
    fs::permissions(fake_npm,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add);
    ScopedEnv path{"PATH", fake_bin};

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"install", "video-proof"}) == 0);
        REQUIRE(output.out.str().find("Installed Video Proof 0.0.0") != std::string::npos);
    }

    auto wrapper = tools_install_home() / "tools" / "npm-packages" / "video-proof" / "run.sh";
    auto manifest = wrapper.parent_path() / "manifest.json";
    REQUIRE(fs::exists(wrapper));
    REQUIRE(fs::exists(manifest));
    const auto manifest_text = read_file(manifest);
    REQUIRE(manifest_text.find("\"artifact_pack_command\": \"python3 tools/local-ci/pack_video_proof_tool.py --json\"") != std::string::npos);
    REQUIRE(manifest_text.find("\"artifact_pack_npm_script\": \"npm --prefix tools/local-ci run pack-video-proof-tool -- --json\"") != std::string::npos);
    REQUIRE(manifest_text.find("\"artifact_verify_command\": \"python3 tools/local-ci/pack_video_proof_tool.py --verify <manifest> --json\"") != std::string::npos);
    REQUIRE(manifest_text.find("\"artifact_manifest_schema\": \"pulp.video-proof-tool-package.v1\"") != std::string::npos);

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"path", "video-proof"}) == 0);
        REQUIRE(output.out.str().find(wrapper.string()) != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"doctor", "video-proof"}) == 0);
        REQUIRE(output.out.str().find("Video Proof") != std::string::npos);
        REQUIRE(output.out.str().find("pulp tool doctor video-proof --run") != std::string::npos);
    }

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"doctor", "video-proof", "--run"}) == 0);
        REQUIRE(output.out.str().find("Video Proof smoke check passed") != std::string::npos);
    }
#endif
}

TEST_CASE("tool command reports registry and argument failures deterministically",
          "[cli][tool-registry][command][issue-643]") {
    TempDir tmp;
    ScopedEnv home{"PULP_HOME", tmp.path / "home"};
    auto repo = tmp.path / "repo";
    fs::create_directories(repo / "subdir");
    ScopedCurrentPath cwd{repo / "subdir"};

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"list"}) == 1);
        REQUIRE(output.err.str().find("Tool registry not found") != std::string::npos);
    }

    fs::create_directories(repo / "tools" / "packages");
    write_file(repo / "tools" / "packages" / "tool-registry.json", "[]");
    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"list"}) == 1);
        REQUIRE(output.err.str().find("Tool registry is not a valid JSON object") !=
                std::string::npos);
    }

    const auto platform = quote_json(current_platform_key());
    write_file(repo / "tools" / "packages" / "tool-registry.json",
               std::string(R"({
  "schema_version": 1,
  "tools": {
    "needs-unavailable-dep": {
      "display_name": "Needs Unavailable Dependency",
      "description": "Dependency failure fixture",
      "install_method": "binary_download",
      "pinned_version": "1.0.0",
      "requires_tools": ["unavailable-tool"],
      "binary_sources": {
        ")" + platform + R"(": {
          "url_template": "https://example.invalid/needs-dep-${version}.tar.gz",
          "archive_format": "tar.gz",
          "binary_name": "needs-unavailable-dep"
        }
      }
    },
    "available-tool-fixture": {
      "display_name": "Available Tool",
      "description": "Available but not installed",
      "install_method": "binary_download",
      "pinned_version": "1.0.0",
      "binary_sources": {
        ")") + platform + R"(": {
          "url_template": "https://example.invalid/available-${version}.tar.gz",
          "archive_format": "tar.gz",
          "binary_name": "available-tool-fixture"
        }
      }
    },
    "manual-tool": {
      "display_name": "Manual Tool",
      "description": "Unsupported install method fixture",
      "install_method": "manual",
      "pinned_version": "1.0.0"
    },
    "unavailable-tool": {
      "display_name": "Unavailable Tool",
      "description": "No source fixture",
      "install_method": "binary_download",
      "pinned_version": "1.0.0"
    }
  }
}
)");

    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"path"}) == 1);
        REQUIRE(output.err.str().find("Usage: pulp tool path") != std::string::npos);
    }
    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"uninstall"}) == 1);
        REQUIRE(output.err.str().find("Usage: pulp tool uninstall") != std::string::npos);
    }
    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"doctor"}) == 1);
        REQUIRE(output.out.str().find("Available Tool") != std::string::npos);
        REQUIRE(output.out.str().find("not installed") != std::string::npos);
        REQUIRE(output.out.str().find("Unavailable Tool") != std::string::npos);
        REQUIRE(output.out.str().find(std::string("not available for ") + current_platform_key()) !=
                std::string::npos);
    }
    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"install", "manual-tool"}) == 1);
        REQUIRE(output.err.str().find("Unknown install method: manual") != std::string::npos);
    }
    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"install", "unavailable-tool"}) == 1);
        REQUIRE(output.err.str().find(std::string("is not available for ") +
                                      current_platform_key()) != std::string::npos);
    }
    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"install", "needs-unavailable-dep"}) == 1);
        REQUIRE(output.err.str().find("Failed to install dependency unavailable-tool") !=
                std::string::npos);
    }
    auto available_path = managed_binary_path(tools_install_home(), "available-tool-fixture", "1.0.0",
                                              "available-tool-fixture");
    touch_file(available_path);
    write_file(available_path.parent_path() / "manifest.json",
               "{\"version\":\"1.0.0\",\"tool_id\":\"available-tool-fixture\"}\n");
    {
        ScopedOutput output;
        REQUIRE(cmd_tool({"install", "--all"}) == 1);
        REQUIRE(output.err.str().find("Unknown install method: manual") != std::string::npos);
    }
}
