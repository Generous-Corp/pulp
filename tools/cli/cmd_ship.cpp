// cmd_ship.cpp — pulp ship command
// Handles: sign, notarize, package, appcast, check

#include "cli_common.hpp"
#include "sdk_distribution_guard.hpp"
#include "notary_env.hpp"
#include "private_temp_dir.hpp"
#include "ship_dev_build_guard.hpp"
#include "ship_tracing_guard.hpp"
#include "ship_artifact_scan_guard.hpp"
#include "tartci_lease.hpp"
#include "inspector_container_report.hpp"
#include "inspector_shipping_report.hpp"
#include "json_writer.hpp"
#include "mac_runtime_validators.hpp"
#include "shell_redirect.hpp"
#include "ship_bundle_strip.hpp"
#include "ship_child_process.hpp"
#include "xcode_developer_path.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <cctype>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string_view>

#if !defined(_WIN32)
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <pulp/ship/android.hpp>
#include <pulp/ship/appcast.hpp>
#include <pulp/ship/codesign.hpp>
#include <pulp/ship/installer.hpp>

#include <pulp/format/reload/key_store.hpp>
#include <pulp/format/reload/pack_build.hpp>
#include <pulp/format/reload/pack_signing_ui.hpp>
#include <pulp/format/reload/swap_pack.hpp>
#include <pulp/runtime/base64.hpp>
#include <pulp/runtime/crypto.hpp>

#include <cstdint>
#include <cstdio>
#include <optional>

// MSVC spells the POSIX pipe helpers with a leading underscore. cmd_ship.cpp
// uses popen/pclose to shell out (notarytool, makensis); map them so the CLI
// compiles on Windows. Sibling CLI translation units carry the same guard.
#ifdef _WIN32
#  define popen _popen
#  define pclose _pclose
#endif

// ── Config fallback helper ──────────────────────────────────────────────────
// Resolve a ship config value: CLI flag → env var → global config.toml

static std::string ship_config(const std::string& cli_val,
                                const std::string& env_name,
                                const std::string& section,
                                const std::string& key) {
    if (!cli_val.empty()) return cli_val;
    if (!env_name.empty()) {
        if (auto env = pulp::runtime::get_env(env_name))
            if (!env->empty()) return *env;
    }
    return read_user_config_value(section, key);
}

static bool take_ship_value(const std::vector<std::string>& args,
                            size_t& i,
                            const std::string& subcommand,
                            const std::string& flag,
                            std::string& out) {
    if (i + 1 >= args.size() || args[i + 1].empty()) {
        std::cerr << "pulp ship " << subcommand << ": " << flag
                  << " requires a value\n";
        return false;
    }
    out = args[++i];
    return true;
}

static int unknown_ship_arg(const std::string& subcommand,
                            const std::string& arg) {
    std::cerr << "pulp ship " << subcommand << ": unknown argument: "
              << arg << "\n";
    return 2;
}

static int print_ship_help() {
    std::cout << "pulp ship — signing, notarization, packaging, and update feeds\n\n";
    std::cout << "Subcommands:\n";
    std::cout << "  sign       Sign plugin bundles or Android artifacts\n";
    std::cout << "             --identity \"Developer ID Application: ...\"  (macOS/Windows)\n";
    std::cout << "             --path <artifact>  "
                 "(sign one explicit desktop artifact; .pkg is signed by package)\n";
    std::cout << "             --target android --keystore key.jks  (Android)\n";
    std::cout << "             --skip-artifact-scan  (override the release-artifact "
                 "forbidden-marker scan "
                 "of the bytes being signed; package and check honor it too)\n";
    std::cout << "  notarize   Submit signed bundles for Apple notarization (macOS)\n";
    std::cout << "             --api-key <p8> --api-key-id <id> --api-issuer <uuid>   (preferred)\n";
    std::cout << "             --apple-id you@example.com --team-id ABCDE12345        (legacy)\n";
    std::cout << "             --path <dmg|pkg|zip>  (notarize+staple an explicit artifact; repeatable; not a raw .app)\n";
    std::cout << "             --env-file <path>  (override ~/.config/pulp/secrets/notary.env)\n";
    std::cout << "             --staple   (staple only, skip submission)\n";
    std::cout << "             --dry-run  (print resolved notarytool argv, no submission)\n";
    std::cout << "  package    Create installers for the target platform\n";
    std::cout << "             --version 1.0.0\n";
    std::cout << "             --pkg | --dmg  (item 7.5: per-artifact macOS packaging)\n";
    std::cout << "             --allow-tracing  (override the guard that refuses a PULP_TRACING=ON build)\n";
    std::cout << "             --allow-dev-build  (ship a PULP_DEV_BUILD=ON build dir as it is "
                 "instead of building build-ship/; sign honors it too)\n";
    std::cout << "             --ship-inspector  (acknowledge an exactly declared inspector endpoint)\n";
    std::cout << "             --ship-inspector-runtime-eval  (separate unsafe-eval acknowledgement)\n";
    std::cout << "             --json  (emit inspector capability evidence)\n";
    std::cout << "             --installer-identity \"Developer ID Installer: ...\"  (sign the .pkg)\n";
    std::cout
        << "             --identity \"Developer ID Application: ...\" [--entitlements <plist>]\n";
    std::cout << "               (re-sign stripped plug-in copies; macOS)\n";
    std::cout
        << "             --keep-symbols  (ship plug-in bundles without stripping local symbols)\n";
    std::cout << "             --target android --keystore key.jks --abi arm64-v8a|x86_64|all\n";
    std::cout << "  release    macOS: sign → package → notarize → staple in one command\n";
    std::cout << "             --target macos --identity \"...\" --apple-id ... --team-id ...\n";
    std::cout << "             --installer-identity \"Developer ID Installer: ...\"  (.pkg signing)\n";
    std::cout << "             [--entitlements <plist>]  (sign and re-sign plug-ins with these)\n";
    std::cout << "             --pkg | --dmg   (notarizes the signed .pkg/.dmg it builds) (item 7.5)\n";
    std::cout << "             --ship-inspector [--ship-inspector-runtime-eval]  (package acknowledgements)\n";
    std::cout << "             --skip-sign | --skip-package | --skip-notarize      (CI flags)\n";
    std::cout << "  share      One-shot: sign → (wrap .app in DMG) → notarize → staple → verify\n";
    std::cout << "             <app|dmg|pkg> --identity \"...\" [--version X.Y.Z] [--output <dir>]\n";
    std::cout << "             [--entitlements <plist>] [creds]\n";
    std::cout << "             [--ship-inspector] [--ship-inspector-runtime-eval]\n";
    std::cout << "             --dry-run  (print the plan without doing anything)\n";
    std::cout << "  appcast    Generate Sparkle-compatible update feed\n";
    std::cout << "             --url <artifact-or-url> [--download-url https://...] --version 1.0.0\n";
    std::cout << "             [--build-number N] [--min-os 12.0] [--channel beta]\n";
    std::cout << "             [--sign-key-file <ed25519-key-file>]  (never pass a key on argv)\n";
    std::cout << "             [--notes <text> | --notes-html-file <file.html>]\n";
    std::cout << "             [--release-notes-url <url>] [--full-release-notes-url <url>]\n";
    std::cout << "             [--installation-type auto|package|none] [--pub-date <RFC 2822>]\n";
    std::cout << "  check      Check signing status of built desktop plugins or Android APK/AAB artifacts\n";
    std::cout << "             --json  (include inspector capability declarations)\n";
    std::cout << "             --target android  (check APK/AAB in artifacts/)\n";
    std::cout << "             --skip-artifact-scan  (report signing only; skip the "
                 "forbidden-marker scan)\n";
    std::cout << "  doctor     Make signing+notarization non-interactive (no keychain/1Password prompt)\n";
    std::cout << "             --check-online  (validate the .p8 against Apple, refresh pulp-notary profile)\n";
    std::cout << "             --print-env     (emit resolved identity/keychain handles; no secrets)\n";
    std::cout << "  auv3-xcodeproj  Generate an Xcode project for an AUv3 target\n";
    std::cout << "             <target> [--sdk iphonesimulator|iphoneos|macosx]\n";
    std::cout << "             [--output <dir>] [--open] [--dry-run]\n";
    std::cout << "  swap-pack  Sign a hot-reload UX bundle into a swap pack\n";
    std::cout << "             --bundle <dir> --plugin-id <id> [--pack-version N] [--channel c]\n";
    std::cout << "             [--sign-key <file>] [--out <manifest.json>] [--yes]\n";
    std::cout << "             [--backup-github [--repo owner/name]]  (publish the signing\n";
    std::cout << "              key as a GitHub secret in the PLUGIN repo — never core Pulp)\n";
    std::cout << "             (capabilities are inferred from the bundle's JS; the key is\n";
    std::cout << "              reused from the macOS keychain or the --sign-key file)\n";
    return 0;
}

// A file the ship flow takes from Pulp itself. A source checkout has it at
// `checkout_rel`; an SDK consumer project (pulp.toml, no core/) uses the copy
// its selected SDK installs under share/pulp/ship. When neither exists, the
// path returned is the one the caller should name in its error.
static fs::path ship_support_file(const fs::path& root, const fs::path& checkout_rel,
                                  const std::string& sdk_name) {
    auto in_checkout = root / checkout_rel;
    if (fs::exists(in_checkout) || fs::exists(root / "core") || !fs::exists(root / "pulp.toml")) {
        return in_checkout;
    }
    auto sdk = resolve_standalone_sdk(root, /*materialize=*/false);
    if (sdk.resolved_sdk_dir.empty())
        return in_checkout;
    return sdk.resolved_sdk_dir / "share" / "pulp" / "ship" / sdk_name;
}

// Path to the non-interactive-signing doctor script.
static fs::path signing_doctor_script(const fs::path& root) {
    return ship_support_file(root, fs::path("tools") / "scripts" / "ensure_signing_ready.sh",
                             "ensure_signing_ready.sh");
}

static fs::path default_entitlements(const fs::path& root) {
    return ship_support_file(root, fs::path("ship") / "templates" / "entitlements.plist",
                             "entitlements.plist");
}

// Fail-closed, quiet, idempotent preflight: materialize and prove the dedicated
// signing keychain before any production codesign invocation.  A failed
// preflight must never fall through to login-keychain lookup, which can open a
// GUI password dialog in an unattended session.
static bool run_signing_preflight(const fs::path& root) {
    auto script = signing_doctor_script(root);
    if (!fs::exists(script)) {
        std::cerr << "pulp ship sign: missing unattended signing preflight: "
                  << script.string() << "\n";
        return false;
    }
    if (run("/bin/bash " + shell_quote(script.string()) + " --quiet") != 0) {
        std::cerr << "pulp ship sign: unattended signing preflight failed; "
                     "refusing to invoke codesign. Run `pulp ship doctor`.\n";
        return false;
    }
    return true;
}

// Ship-time PULP_TRACING guard. Refuses to sign/package/release an artifact
// built with Perfetto tracing compiled in — a dev-only build that must never
// reach a customer (an ~80 MB ring + a `.pftrace` written inside their DAW).
// Scans the given roots for the runtime sentinel (pulp::cli::kTracingShipSentinel).
// Returns 0 when clean or when `allow_tracing` overrides; non-zero (and prints a
// loud, actionable error naming the offending file) when a traced artifact is
// found. A missing path is skipped, not an error.
static int enforce_no_tracing(const std::vector<fs::path>& roots,
                              bool allow_tracing) {
    for (const auto& r : roots) {
        std::error_code ec;
        if (r.empty() || !fs::exists(r, ec) || ec) continue;
        auto offender = pulp::cli::artifact_tracing_offender(r);
        if (offender.empty()) continue;
        if (allow_tracing) {
            std::cerr << "⚠︎  pulp ship: artifact was built with PULP_TRACING=ON ("
                      << offender.string()
                      << ") — proceeding because --allow-tracing was passed.\n";
            return 0;
        }
        std::cerr
            << "Error: refusing to ship a binary built with PULP_TRACING=ON.\n"
            << "  Offending artifact: " << offender.string() << "\n"
            << "  Perfetto tracing is a DEV-ONLY build (an ~80 MB in-memory ring\n"
            << "  and a .pftrace written inside the host). Rebuild with tracing off\n"
            << "  (the default: `pulp build` / `-DPULP_TRACING=OFF`) and re-run,\n"
            << "  or pass --allow-tracing to override deliberately.\n";
        return 1;
    }
    return 0;
}

// Runs `cmd` with no stdin and both output streams captured into `out`.
// Returns the command's exit status, or -1 when it could not be started.
static int run_captured_command(const std::string& cmd, std::string& out) {
    out.clear();
    FILE* pipe = popen((cmd + " </dev/null 2>&1").c_str(), "r");
    if (!pipe)
        return -1;
    char buf[4096];
    while (size_t n = fread(buf, 1, sizeof(buf), pipe))
        out.append(buf, n);
    const int status = pclose(pipe);
#if defined(_WIN32)
    return status;
#else
    if (status == -1)
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
#endif
}

// Ship-time release-artifact scan. Runs PulpReleaseArtifactScan.cmake, the one
// scanner behind every "a release artifact must not contain X" check, over the
// native binaries of the artifacts about to be signed, packaged or reported on,
// with the gates the build directory's cache and the installed SDK's provenance
// prove (ship_artifact_scan_guard.hpp). The build's ctests hold the same list
// on the artifact classes they build; this holds it on the bytes that leave
// the machine. Returns 0 when the scan is clean, or when nothing applies and
// says which (no cache, no gate recorded, no scanner installed, no native
// binary). Returns 1 with the scanner's report when a forbidden marker is
// present, unless `skip_scan` overrides, which prints a loud warning. A scan
// that could not run or reach a verdict (a symlink or unreadable artifact, a
// runner that failed to start, the scanner's own FATAL for no evidence) also
// refuses, reported as `scan-error` so automation reading `check --json` can
// tell "the binary is dirty" from "the scan did not happen". On Windows the
// scan is skipped and says so: the runner would go through cmd.exe and an
// MSVC host has no nm.
static int enforce_release_artifact_scan(const fs::path& build_dir,
                                         const std::vector<fs::path>& artifacts, bool skip_scan,
                                         const std::string& stage, std::string* status = nullptr) {
    const std::string who = "pulp ship " + stage;
    const auto report_status = [status](const char* value) {
        if (status)
            *status = value;
    };
    report_status("skipped");
    if (skip_scan) {
        report_status("overridden");
        std::cerr << "⚠︎  " << who
                  << ": release-artifact scan skipped because --skip-artifact-scan was passed.\n";
        return 0;
    }
    if (!pulp::cli::release_scan_supported()) {
        std::cout
            << who
            << ": release-artifact scan skipped: not supported on Windows (the scanner needs "
               "a POSIX shell and nm); the build's own release-artifact ctests hold the list.\n";
        return 0;
    }
    const auto cache = pulp::cli::read_cmake_cache(build_dir);
    if (!cache) {
        std::cout << who << ": release-artifact scan skipped: " << build_dir.string()
                  << " has no CMakeCache.txt to derive the build's gates from.\n";
        return 0;
    }
    const auto gates =
        pulp::cli::release_scan_gates(*cache, pulp::cli::read_sdk_provenance(*cache));
    std::string gate_list;
    for (const auto& gate : gates)
        gate_list += (gate_list.empty() ? "" : ";") + gate;
    if (gates.empty()) {
        std::cout << who
                  << ": release-artifact scan skipped: the build recorded none of the options "
                     "the forbidden-marker list gates on.\n";
        return 0;
    }
    const auto script = pulp::cli::release_scan_script(*cache);
    if (!script) {
        std::cout << who << ": release-artifact scan skipped: " << pulp::cli::kReleaseScanScriptName
                  << " is neither beside the build's source tree nor in its SDK.\n";
        return 0;
    }
    const auto scan_error = [&](const std::string& why) {
        report_status("scan-error");
        std::cerr << "Error: refusing to " << stage
                  << ": the release-artifact scan could not reach a verdict.\n"
                  << why << (why.empty() || why.back() == '\n' ? "" : "\n")
                  << "  Nothing was found or cleared; fix the input or the scanner, or pass "
                     "--skip-artifact-scan to override deliberately.\n";
        return 1;
    };
    std::vector<fs::path> targets;
    for (const auto& artifact : artifacts) {
        if (artifact.empty())
            continue;
        std::string why;
        auto found = pulp::cli::release_scan_targets(artifact, &why);
        if (!why.empty())
            return scan_error("  " + why);
        targets.insert(targets.end(), found.begin(), found.end());
    }
    if (targets.empty())
        return 0; // a disk image or a flat package: nothing native to read
    std::string cmd;
    for (const auto& arg : pulp::cli::release_scan_argv(pulp::cli::release_scan_cmake(*cache),
                                                        *script, gates, targets, who))
        cmd += (cmd.empty() ? "" : " ") + shell_quote(arg);
    std::string report;
    const int rc = run_captured_command(cmd, report);
    if (rc == -1)
        return scan_error("  could not start: " + cmd);
    // The scanner's own verdict text; anything else non-zero is the scanner
    // failing (nm on an unreadable input, no evidence source) rather than a hit.
    if (rc != 0 && report.find("forbidden marker(s) present") == std::string::npos)
        return scan_error(report);
    if (rc == 0) {
        report_status("clean");
        std::cout << who << ": release-artifact scan clean over " << targets.size()
                  << (targets.size() == 1 ? " binary" : " binaries") << " (gates: " << gate_list
                  << ").\n";
        return 0;
    }
    report_status("forbidden-marker");
    std::cerr << "Error: refusing to " << stage
              << " an artifact that carries a forbidden release marker.\n"
              << report << (report.empty() || report.back() == '\n' ? "" : "\n")
              << "  The scan ran " << script->string() << " with the gates the build's cache "
              << "and SDK provenance prove (" << gate_list << ").\n"
              << "  Rebuild from a release configure (pulp ship builds build-ship/ for a dev "
                 "build), or pass\n"
              << "  --skip-artifact-scan to override deliberately.\n";
    return 1;
}

// The JS engine the build directory was configured with, read from its
// CMakeCache (PULP_JS_ENGINE). Empty when no cache or no entry exists.
static std::string configured_js_engine(const fs::path& build_dir) {
    std::ifstream in(build_dir / "CMakeCache.txt");
    std::string line;
    const std::string prefix = "PULP_JS_ENGINE:";
    while (std::getline(in, line)) {
        if (line.rfind(prefix, 0) != 0)
            continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            return {};
        auto value = line.substr(eq + 1);
        while (!value.empty() && (value.back() == '\r' || value.back() == ' '))
            value.pop_back();
        return value;
    }
    return {};
}

// Whether `plist` sets `key` to <true/>: the key's next element, skipping
// whitespace and comments, must be <true/>.
static bool plist_grants(const std::string& plist, std::string_view key) {
    const std::string tag = "<key>" + std::string(key) + "</key>";
    auto pos = plist.find(tag);
    if (pos == std::string::npos)
        return false;
    pos += tag.size();
    while (pos < plist.size()) {
        if (std::isspace(static_cast<unsigned char>(plist[pos]))) {
            ++pos;
        } else if (plist.compare(pos, 4, "<!--") == 0) {
            const auto close = plist.find("-->", pos + 4);
            if (close == std::string::npos)
                return false;
            pos = close + 3;
        } else {
            return plist.compare(pos, 7, "<true/>") == 0 || plist.compare(pos, 8, "<true />") == 0;
        }
    }
    return false;
}

// Whether `artifact` runs as its own process. A plug-in bundle (.vst3,
// .component, .clap, .aaxplugin) is loaded into its host, and the host
// process's entitlements, not the plug-in's, decide whether JIT pages may be
// mapped; an app, an app extension or a bare executable carries its own.
static bool runs_as_own_process(const fs::path& artifact) {
    const auto ext = artifact.extension().string();
    return ext == ".app" || ext == ".appex" || ext.empty();
}

// Hardened-runtime JIT policy for the entitlements `ship` is about to apply.
//
// com.apple.security.cs.allow-jit is the one approved JIT entitlement (V8 and
// JavaScriptCore map JIT pages with MAP_JIT, which it covers). A plist that
// asks for executable memory any other way (allow-unsigned-executable-memory,
// disable-executable-page-protection) without allow-jit is refused for every
// artifact and engine.
//
// For a V8 or JavaScriptCore build (PULP_JS_ENGINE in the build's CMakeCache),
// an artifact that runs as its own process must grant allow-jit, or it signs
// cleanly and then fails when the engine starts. Plug-in bundles are exempt:
// they run under their host's entitlements, so the default ship entitlements,
// which grant no JIT, are correct for them. Returns 0 when the policy holds.
static int enforce_jit_entitlement(const fs::path& build_dir, const fs::path& entitlements,
                                   const std::vector<fs::path>& artifacts) {
    std::string plist;
    {
        std::ifstream in(entitlements);
        plist.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const bool allow_jit = plist_grants(plist, "com.apple.security.cs.allow-jit");
    if (!allow_jit) {
        for (const auto* unapproved :
             {"com.apple.security.cs.allow-unsigned-executable-memory",
              "com.apple.security.cs.disable-executable-page-protection"}) {
            if (!plist_grants(plist, unapproved))
                continue;
            std::cerr << "Error: refusing to sign with " << unapproved << ".\n"
                      << "  Entitlements: " << entitlements.string() << "\n"
                      << "  The approved JIT entitlement is com.apple.security.cs.allow-jit\n"
                      << "  (MAP_JIT); grant that instead, and only where a JIT engine runs.\n";
            return 1;
        }
    }

    const auto engine = configured_js_engine(build_dir);
    if (allow_jit || (engine != "v8" && engine != "jsc"))
        return 0;
    for (const auto& artifact : artifacts) {
        if (!runs_as_own_process(artifact))
            continue;
        std::cerr << "Error: refusing to sign a PULP_JS_ENGINE=" << engine
                  << " app without the allow-jit entitlement.\n"
                  << "  Artifact: " << artifact.string() << "\n"
                  << "  Entitlements: " << entitlements.string() << "\n"
                  << "  " << engine << " maps JIT pages with MAP_JIT, which the hardened runtime\n"
                  << "  permits only under com.apple.security.cs.allow-jit. Pass --entitlements\n"
                  << "  with a plist that grants allow-jit (the AUv3 templates emit it per\n"
                  << "  engine). Plug-in bundles run under their host's entitlements and\n"
                  << "  need no JIT grant of their own.\n";
        return 1;
    }
    return 0;
}

// A dev build dir (PULP_DEV_BUILD=ON) records the on-disk UI_SCRIPT, theme and
// asset-root paths for the hot-reload loop, so its artifacts would name, and
// read from, the developer's source tree. cmd_ship() redirects such a project
// to build-ship/ before reaching sign/package; this is only reached with the
// dev dir when --allow-dev-build asked for it, and says so.
static int enforce_no_dev_build(const fs::path& build_dir, bool allow_dev_build) {
    if (!pulp::cli::build_dir_is_dev_build(build_dir))
        return 0;
    if (allow_dev_build) {
        std::cerr << "⚠︎  pulp ship: " << build_dir.string()
                  << " was configured with PULP_DEV_BUILD=ON — shipping it as it is because "
                     "--allow-dev-build was passed. Its editor can read the on-disk ui.js path.\n";
        return 0;
    }
    std::cerr << "Error: " << build_dir.string()
              << " is a dev build (PULP_DEV_BUILD=ON); ship from "
              << pulp::cli::ship_build_dir(build_dir.parent_path()).string()
              << " or pass --allow-dev-build.\n";
    return 1;
}

// Configure (when needed) and build the shippable sibling of a dev build dir:
// <root>/build-ship, carrying every entry of the dev cache except the dev-only
// switches through an initial-cache script, with PULP_DEV_BUILD=OFF. The
// configure re-runs when the dev cache changed or the carried entries differ;
// the build goes through the same host lease, QoS, watchdog and build-dir lock
// as `pulp build`. Refuses when build-ship lacks a plug-in artifact the dev
// build has, so a format that fell out of the configure is never shipped
// without anyone noticing.
static int ensure_ship_build(const fs::path& root, const fs::path& dev_build_dir,
                             const fs::path& ship_dir, bool dev_shared = false) {
    if (dev_shared)
        std::cout << "pulp ship: " << dev_build_dir.filename().string()
                  << "/ links plug-ins against the development-only shared Pulp runtime "
                     "(PULP_DEV_SHARED_UI=ON).\n"
                  << "           Building the shippable, statically linked build in "
                  << ship_dir.string() << " and shipping from there.\n";
    else
        std::cout << "pulp ship: " << dev_build_dir.filename().string()
                  << "/ is a dev build (PULP_DEV_BUILD=ON records the on-disk ui.js hot-reload "
                     "path).\n"
                  << "           Building the shippable build in " << ship_dir.string()
                  << " (PULP_DEV_BUILD=OFF) and shipping from there; "
                     "--allow-dev-build ships the dev build as it is.\n";
    const auto dev_cache = pulp::cli::read_cmake_cache(dev_build_dir).value_or("");
    const auto initial_cache = pulp::cli::ship_build_initial_cache(dev_cache);
    if (pulp::cli::ship_build_needs_configure(dev_build_dir, ship_dir, initial_cache)) {
        std::error_code ec;
        fs::create_directories(ship_dir, ec);
        const auto initial_cache_path = pulp::cli::ship_initial_cache_path(ship_dir);
        {
            std::ofstream out(initial_cache_path, std::ios::binary | std::ios::trunc);
            if (!out) {
                std::cerr << "pulp ship: cannot write " << initial_cache_path.string() << "\n";
                return 1;
            }
            out << initial_cache;
        }
        std::string configure =
            "cmake -S " + shell_quote(root.string()) + " -B " + shell_quote(ship_dir.string());
        for (const auto& arg : pulp::cli::ship_build_configure_args(dev_cache, initial_cache_path))
            configure += " " + shell_quote(arg);
        if (int rc = run_with_spinner(configure, "Configuring (shippable)"); rc != 0)
            return rc;
    }
    if (int rc = run_governed_cmake_build(root, ship_dir, {}, "pulp-ship-build",
                                          GovernedBuildOutput::Spinner, "Building (shippable)",
                                          "pulp ship: ");
        rc != 0)
        return rc;
    const auto mismatch = pulp::cli::plugin_artifact_set_mismatch(
        pulp::cli::plugin_artifact_set(dev_build_dir), pulp::cli::plugin_artifact_set(ship_dir));
    if (!mismatch.empty()) {
        std::cerr << "Error: refusing to ship from " << ship_dir.string() << ": " << mismatch
                  << ".\n"
                  << "  The dev build's configuration did not carry over completely; compare "
                  << dev_build_dir.string() << "/CMakeCache.txt with "
                  << pulp::cli::ship_initial_cache_path(ship_dir).string()
                  << ", or pass --allow-dev-build to ship the dev build as it is.\n";
        return 1;
    }
    return 0;
}

static int enforce_no_vellum_d15(const std::vector<fs::path>& artifacts) {
    for (const auto& artifact : artifacts) {
        const auto offender = pulp::cli::vellum_d15_artifact_offender(artifact);
        if (offender.empty())
            continue;
        std::cerr << "Error: refusing to ship a development-only Vellum D15 "
                     "GPU-audio artifact.\n"
                  << "  Offending artifact: " << offender.string() << "\n"
                  << "  Rebuild the selected product without D15 before signing, "
                     "packaging, sharing, notarizing, or releasing it.\n";
        return 1;
    }
    return 0;
}

// The command line that rebuilds the project with static plug-in links and
// re-runs the outermost `pulp ship` invocation, for a refusal to print.
static std::string g_dev_shared_fix;

static int enforce_no_dev_shared_ui(const std::vector<fs::path>& artifacts) {
    for (const auto& artifact : artifacts) {
        const auto offender = pulp::cli::dev_shared_artifact_offender(artifact);
        if (offender.empty())
            continue;
        std::cerr << "Error: refusing to distribute a development-only dev-shared build "
                     "(PULP_DEV_SHARED_UI=ON).\n"
                  << "  Offending artifact: " << offender.string() << "\n"
                  << "  It loads Pulp from libpulp-dev-shared-ui.<version>.dylib in its build "
                     "tree, so it fails\n"
                  << "  on any other machine. Rebuild it with static links and re-run:\n"
                  << "    " << g_dev_shared_fix << "\n";
        return 1;
    }
    return 0;
}

static int enforce_no_editor_automation(const std::vector<fs::path>& artifacts) {
    for (const auto& artifact : artifacts) {
        const auto offender = pulp::cli::editor_automation_artifact_offender(artifact);
        if (offender.empty())
            continue;
        std::cerr << "Error: refusing to distribute a plug-in built with the editor-automation "
                     "test seam (PULP_EDITOR_AUTOMATION_EXTENSION=ON).\n"
                  << "  Offending artifact: " << offender.string() << "\n"
                  << "  It lets any host process drive its editor. Reconfigure with "
                     "-DPULP_EDITOR_AUTOMATION_EXTENSION=OFF, rebuild, and re-run.\n";
        return 1;
    }
    return 0;
}

// Development-only runtimes and test seams that must never reach a distributed
// artifact. A dev-shared build, or one with the editor-automation seam, may
// still be signed with a local identity (ad hoc or Apple Development) so a
// host on this machine loads it; `allow_dev_shared` says so.
static int enforce_no_development_runtimes(const std::vector<fs::path>& artifacts,
                                           bool allow_dev_shared = false) {
    if (int rc = enforce_no_vellum_d15(artifacts); rc != 0)
        return rc;
    if (allow_dev_shared)
        return 0;
    if (int rc = enforce_no_editor_automation(artifacts); rc != 0)
        return rc;
    return enforce_no_dev_shared_ui(artifacts);
}

// Containers another tool built (a .zip, a flat .pkg, a .dmg) cannot be
// scanned as bytes: their payloads are compressed. `notarize` and `share`
// open each one read-only into a private temp dir and run the same
// development-runtime scans on what is inside, recursing into the containers
// it holds down to kShipContainerDepthLimit levels; a deeper one is refused.
// A container that cannot be opened is refused, because the guards fail
// closed. Symlinks inside a container are not followed out of it.
enum class ShipContainer { None, Zip, Pkg, Dmg };
constexpr int kShipContainerDepthLimit = 3;

// Recognized by content, so a renamed archive is still opened: a zip by its
// local-file header, a flat pkg by its xar header, a UDIF disk image by the
// "koly" trailer in its last 512 bytes. The extension catches the rest.
static ShipContainer ship_container_kind(const fs::path& artifact) {
    std::error_code ec;
    if (!fs::is_regular_file(artifact, ec) || ec)
        return ShipContainer::None;
    std::ifstream in(artifact, std::ios::binary);
    char head[4] = {};
    in.read(head, 4);
    if (in.gcount() == 4) {
        if (std::string_view(head, 4) == std::string_view("PK\x03\x04", 4))
            return ShipContainer::Zip;
        if (std::string_view(head, 4) == "xar!")
            return ShipContainer::Pkg;
    }
    const auto size = fs::file_size(artifact, ec);
    if (!ec && size >= 512) {
        in.clear();
        in.seekg(static_cast<std::streamoff>(size - 512));
        char tail[4] = {};
        in.read(tail, 4);
        if (in.gcount() == 4 && std::string_view(tail, 4) == "koly")
            return ShipContainer::Dmg;
    }
    auto ext = artifact.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".zip")
        return ShipContainer::Zip;
    if (ext == ".pkg")
        return ShipContainer::Pkg;
    if (ext == ".dmg")
        return ShipContainer::Dmg;
    return ShipContainer::None;
}

#if defined(__APPLE__)
// The container tools run with stdin, stdout and stderr on /dev/null. An
// image with a licence agreement or a password would otherwise wait on the
// terminal for an answer nobody gives, and `notarize` would hang instead of
// refusing; hdiutil also takes its passphrase from stdin (-stdinpass), so an
// encrypted image fails at once.
//
// A SIGINT, SIGTERM or SIGHUP during a scan is cleaned up from the signal
// handler: the running tool is killed, each mounted image is detached and the
// scan's temp root removed, with fork/execv/waitpid only (async-signal-safe),
// and the signal is then re-raised with its default action. Paths live in
// fixed buffers so the handler never allocates. Best effort: a SIGKILL cannot
// be handled.
namespace ship_scan_signals {
constexpr int kSlots = kShipContainerDepthLimit + 1;
char root[PATH_MAX] = {};
char mounts[kSlots][PATH_MAX] = {};
volatile sig_atomic_t tool = 0;

sigset_t handled_signals() {
    sigset_t set;
    sigemptyset(&set);
    for (const int sig : pulp::cli::kShipScanSignals)
        sigaddset(&set, sig);
    return set;
}

// Holds the handled signals off while shared state the handler reads is
// half-written: a path copied into a slot, a pid recorded for a new child.
struct BlockSignals {
    sigset_t previous;
    BlockSignals() {
        const sigset_t block = handled_signals();
        sigprocmask(SIG_BLOCK, &block, &previous);
    }
    ~BlockSignals() {
        sigprocmask(SIG_SETMASK, &previous, nullptr);
    }
};

using pulp::cli::spawn_quiet;
using pulp::cli::wait_exit_code;

// Each piece of state is cleared as it is consumed, so a second run of cleanup
// (a pending signal delivered after a handler returns) finds nothing left to
// do: it never re-kills a pid that was already reaped and may have been
// reused, or detaches and removes paths twice.
void cleanup(int sig) {
    if (const pid_t running = static_cast<pid_t>(tool); running > 0) {
        tool = 0;
        kill(running, SIGKILL);
        wait_exit_code(running);
    }
    for (auto& mount : mounts) {
        if (mount[0] == '\0')
            continue;
        char hdiutil[] = "hdiutil", detach[] = "detach", force[] = "-force";
        char* argv[] = {hdiutil, detach, force, mount, nullptr};
        if (const pid_t pid = spawn_quiet("/usr/bin/hdiutil", argv); pid > 0)
            wait_exit_code(pid);
        mount[0] = '\0';
    }
    if (root[0] != '\0') {
        char rm[] = "rm", rf[] = "-rf";
        char* argv[] = {rm, rf, root, nullptr};
        if (const pid_t pid = spawn_quiet("/bin/rm", argv); pid > 0)
            wait_exit_code(pid);
        root[0] = '\0';
    }
    // Default actions for all three before re-raising: the raised signal, and
    // any other one already pending, terminate the process instead of running
    // this handler again.
    for (const int handled : pulp::cli::kShipScanSignals)
        signal(handled, SIG_DFL);
    raise(sig);
}

bool copy_path(char* slot, const fs::path& path) {
    const auto text = path.string();
    if (text.size() >= PATH_MAX)
        return false;
    std::memcpy(slot, text.c_str(), text.size() + 1);
    return true;
}

// Installs the handlers for the outermost scan and restores the previous
// ones when it ends.
struct Guard {
    struct sigaction previous[3] = {};
    explicit Guard(const fs::path& scan_root) {
        copy_path(root, scan_root);
        struct sigaction action = {};
        action.sa_handler = cleanup;
        // A second, different signal waits until the first cleanup re-raises,
        // so cleanup never runs inside itself.
        action.sa_mask = handled_signals();
        for (int i = 0; i < 3; ++i)
            sigaction(pulp::cli::kShipScanSignals[i], &action, &previous[i]);
    }
    ~Guard() {
        for (int i = 0; i < 3; ++i)
            sigaction(pulp::cli::kShipScanSignals[i], &previous[i], nullptr);
        root[0] = '\0';
    }
};
} // namespace ship_scan_signals

// Runs a container tool by absolute path, with no shell and no terminal.
// Returns its exit status, or -1 when it could not run or was killed.
static int run_ship_tool(std::vector<std::string> args) {
    std::vector<char*> argv;
    for (auto& arg : args)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    // Blocked across the spawn so the handler always sees the pid it must
    // kill once the child exists.
    pid_t pid = -1;
    {
        ship_scan_signals::BlockSignals blocked;
        pid = ship_scan_signals::spawn_quiet(argv[0], argv.data());
        if (pid > 0)
            ship_scan_signals::tool = pid;
    }
    if (pid <= 0)
        return -1;
    const int rc = ship_scan_signals::wait_exit_code(pid);
    ship_scan_signals::tool = 0;
    return rc;
}

static std::string capture_ship_tool(const std::string& cmd) {
    std::string out;
    if (FILE* pipe = popen((cmd + " </dev/null 2>/dev/null").c_str(), "r")) {
        char buf[4096];
        while (size_t n = fread(buf, 1, sizeof(buf), pipe))
            out.append(buf, n);
        pclose(pipe);
    }
    return out;
}

// A temp dir that is removed, and a disk image mounted in it that is
// detached first, on every path out of the scan.
struct ShipContainerScratch {
    fs::path dir;
    fs::path mountpoint;
    int slot = -1;
    ~ShipContainerScratch() {
        if (!mountpoint.empty())
            run_ship_tool({"/usr/bin/hdiutil", "detach", "-force", mountpoint.string()});
        if (slot >= 0)
            ship_scan_signals::mounts[slot][0] = '\0';
        std::error_code ec;
        if (!dir.empty())
            fs::remove_all(dir, ec);
    }
};

// Bytes a container expands to on the temp volume before it is scanned, or
// nullopt when that cannot be told. A disk image is mounted, not copied.
static std::optional<std::uintmax_t> ship_container_expanded_bytes(const fs::path& artifact,
                                                                   ShipContainer kind,
                                                                   const fs::path& scratch) {
    if (kind == ShipContainer::Zip)
        return pulp::cli::zipinfo_uncompressed_bytes(
            capture_ship_tool("/usr/bin/zipinfo -t " + shell_quote(artifact.string())));
    if (kind == ShipContainer::Pkg) {
        // The compressed expansion is small; its PackageInfo documents
        // declare what each payload installs.
        const auto shallow = scratch / "declared";
        if (run_ship_tool({"/usr/sbin/pkgutil", "--expand", artifact.string(), shallow.string()}) !=
            0)
            return std::nullopt;
        std::uintmax_t total = 0;
        bool found = false;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(shallow, ec), end; !ec && it != end;
             it.increment(ec)) {
            if (it->path().filename() != "PackageInfo" || !it->is_regular_file(ec))
                continue;
            std::ifstream in(it->path(), std::ios::binary);
            std::ostringstream text;
            text << in.rdbuf();
            // A component without a payload (scripts only) installs nothing.
            found = true;
            if (const auto bytes = pulp::cli::pkg_payload_install_bytes(text.str()))
                total += *bytes;
        }
        fs::remove_all(shallow, ec);
        if (!found)
            return std::nullopt;
        // pkgutil --expand-full keeps the shallow layout beside the payloads.
        return total + static_cast<std::uintmax_t>(fs::file_size(artifact, ec));
    }
    return std::uintmax_t{0};
}
#endif

// Scans one container. `chain` names it for messages, outermost first
// ("Outer.dmg > inner.zip"). `scan_root` is the outermost scan's private
// temp dir; each container opens in a fresh directory under it.
static int scan_ship_container(const fs::path& artifact, ShipContainer kind,
                               const std::string& chain, int depth, const fs::path& scan_root) {
    const auto refuse = [&](const std::string& why) {
        std::cerr << "Error: cannot check " << chain << " for development-only runtimes (" << why
                  << ").\n"
                  << "  The check fails closed, so it is not shipped. Ship the bundles it "
                     "was made from, or a container that opens.\n";
        return 1;
    };
    if (depth > kShipContainerDepthLimit)
        return refuse("containers are nested more than " +
                      std::to_string(kShipContainerDepthLimit) + " deep");
#if defined(__APPLE__)
    ShipContainerScratch scratch;
    scratch.dir = scan_root / ("level" + std::to_string(depth));
    std::error_code ec;
    fs::remove_all(scratch.dir, ec);
    fs::create_directories(scratch.dir, ec);
    if (ec)
        return refuse("no private temp dir");
    const fs::path contents = scratch.dir / "contents";

    const auto expanded = ship_container_expanded_bytes(artifact, kind, scratch.dir);
    if (!expanded)
        return refuse(kind == ShipContainer::Zip
                          ? "zipinfo cannot read its size, so it is not extracted"
                          : "pkgutil --expand cannot read its PackageInfo, so it is not expanded");
    if (*expanded > 0) {
        const auto space = fs::space(scratch.dir, ec);
        if (ec)
            return refuse("the temp volume's free space cannot be read");
        if (auto why = pulp::cli::container_space_refusal(*expanded, space.available); !why.empty())
            return refuse(why);
    }

    int rc = 1;
    if (kind == ShipContainer::Zip) {
        rc = run_ship_tool({"/usr/bin/ditto", "-x", "-k", artifact.string(), contents.string()});
    } else if (kind == ShipContainer::Pkg) {
        rc = run_ship_tool(
            {"/usr/sbin/pkgutil", "--expand-full", artifact.string(), contents.string()});
    } else {
        fs::create_directories(contents, ec);
        // Registered before the attach, so a signal during it still detaches.
        scratch.slot = depth - 1;
        {
            ship_scan_signals::BlockSignals blocked;
            ship_scan_signals::copy_path(ship_scan_signals::mounts[scratch.slot], contents);
        }
        rc = run_ship_tool({"/usr/bin/hdiutil", "attach", "-readonly", "-nobrowse", "-noverify",
                            "-noautoopen", "-stdinpass", "-mountpoint", contents.string(),
                            artifact.string()});
        if (rc == 0)
            scratch.mountpoint = contents;
    }
    if (rc != 0)
        return refuse(kind == ShipContainer::Zip   ? "ditto -x -k failed"
                      : kind == ShipContainer::Pkg ? "pkgutil --expand-full failed"
                                                   : "hdiutil attach failed; an encrypted image "
                                                     "or one with a licence agreement (SLA) "
                                                     "cannot be opened unattended");
    auto offender = pulp::cli::vellum_d15_artifact_offender(contents, false);
    const bool d15 = !offender.empty();
    bool automation = false;
    if (!d15) {
        offender = pulp::cli::editor_automation_artifact_offender(contents, false);
        automation = !offender.empty();
    }
    if (!d15 && !automation)
        offender = pulp::cli::dev_shared_artifact_offender(contents, false);
    if (offender == contents)
        return refuse("its contents could not be read");
    if (!offender.empty()) {
        std::cerr << "Error: refusing to distribute " << chain << ": it contains "
                  << (d15          ? "a development-only Vellum D15 GPU-audio runtime"
                      : automation ? "a plug-in built with the editor-automation test seam "
                                     "(PULP_EDITOR_AUTOMATION_EXTENSION=ON)"
                                   : "a development-only dev-shared build (PULP_DEV_SHARED_UI=ON)")
                  << ".\n"
                  << "  Offending file inside it: " << fs::relative(offender, contents).string()
                  << "\n";
        if (d15)
            std::cerr << "  Rebuild what it packages without D15 before shipping it.\n";
        else if (automation)
            std::cerr << "  Rebuild what it packages with -DPULP_EDITOR_AUTOMATION_EXTENSION=OFF "
                         "before shipping it.\n";
        else
            std::cerr << "  Rebuild what it packages with static links and re-run:\n"
                      << "    " << g_dev_shared_fix << "\n";
        return 1;
    }
    // The containers it holds are compressed too; open each of them.
    for (fs::recursive_directory_iterator
             it(contents, fs::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        if (it->is_symlink(ec))
            continue;
        const auto nested = ship_container_kind(it->path());
        if (nested == ShipContainer::None)
            continue;
        const std::string inner = chain + " > " + fs::relative(it->path(), contents).string();
        if (int nested_rc = scan_ship_container(it->path(), nested, inner, depth + 1, scan_root);
            nested_rc != 0)
            return nested_rc;
    }
    if (ec)
        return refuse("its contents could not be listed");
    return 0;
#else
    (void)kind;
    (void)scan_root;
    return refuse("container scanning needs macOS tools");
#endif
}

static int enforce_no_development_runtimes_in_containers(const std::vector<fs::path>& artifacts) {
    for (const auto& artifact : artifacts) {
        const auto kind = ship_container_kind(artifact);
        if (kind == ShipContainer::None)
            continue;
        const auto root = pulp::cli::make_private_temp_dir(
            fs::temp_directory_path() / "pulp-ship-container-scan", "scan");
        if (!root) {
            std::cerr << "Error: cannot check " << artifact.string()
                      << " for development-only runtimes (no private temp dir).\n";
            return 1;
        }
        int rc = 0;
        {
#if defined(__APPLE__)
            ship_scan_signals::Guard guard(*root);
#endif
            rc = scan_ship_container(artifact, kind, artifact.string(), 1, *root);
        }
        std::error_code ec;
        fs::remove_all(*root, ec);
        if (rc != 0)
            return rc;
    }
    return 0;
}

// Backstop for a dev-shared build dir that reaches a distribution step anyway:
// cmd_ship() ships such a project from build-ship/, so this fires only when
// that redirect did not apply. The refusal names the one command that fixes it.
static int refuse_dev_shared_build(const fs::path& build_dir) {
    std::string error;
    if (pulp::cli::dev_shared_build_allows_distribution(build_dir, error))
        return 0;
    std::cerr << "Error: " << error << ".\n"
              << "  Rebuild with static links and re-run:\n"
              << "    " << g_dev_shared_fix << "\n";
    return 1;
}

// Load (or, on first use, create + store) the plugin's Ed25519 signing key from the
// macOS keychain. The key material is kept as a single-line base64 blob under a
// stable, discoverable service name so it is easy to find / rotate / revoke. A freshly
// generated key screams (provenance banner) and is never silently regenerated.
// Returns nullopt off macOS (caller falls back to --sign-key).
static std::optional<pulp::format::reload::KeyMaterial>
reload_signing_key_from_keychain(const std::string& plugin_id) {
#if defined(__APPLE__)
    namespace reload = pulp::format::reload;
    const std::string service = reload::reload_keychain_service(reload::KeyRole::Signing, plugin_id);
    const std::string account = "gen1";

    // Read an existing key.
    std::string find_cmd = "security find-generic-password -s " + shell_quote(service) +
                           " -a " + shell_quote(account) + " -w 2>/dev/null";
    std::string stored;
    if (FILE* pipe = popen(find_cmd.c_str(), "r")) {
        char buf[256];
        while (fgets(buf, sizeof(buf), pipe)) stored += buf;
        pclose(pipe);
    }
    while (!stored.empty() && (stored.back() == '\n' || stored.back() == '\r')) stored.pop_back();
    if (!stored.empty()) {
        if (auto raw = pulp::runtime::base64_decode(stored)) {
            std::string blob(raw->begin(), raw->end());
            if (auto km = reload::parse_key_blob(blob); km && km->valid()) return km;
        }
        std::cerr << "pulp ship swap-pack: keychain entry " << service
                  << " is unreadable; refusing to overwrite it. Fix or remove it.\n";
        return std::nullopt;  // never silently mint a second identity over a corrupt entry
    }

    // First use: generate, store, scream.
    auto kp = pulp::runtime::ed25519_keypair_generate();
    if (!kp) return std::nullopt;
    reload::KeyMaterial km{kp->public_key, kp->private_key};
    const std::string blob = reload::serialize_key_blob(km);
    const std::string b64 = pulp::runtime::base64_encode(
        reinterpret_cast<const std::uint8_t*>(blob.data()), blob.size());
    std::string add_cmd = "security add-generic-password -U -s " + shell_quote(service) +
                          " -a " + shell_quote(account) + " -w " + shell_quote(b64);
    if (run(add_cmd) != 0) {
        std::cerr << "pulp ship swap-pack: failed to store the signing key in the keychain\n";
        return std::nullopt;
    }
    std::cout << reload::key_generation_banner(reload::KeyRole::Signing, service, plugin_id);
    return km;
#else
    (void)plugin_id;
    return std::nullopt;
#endif
}


static int ship_doctor(const std::vector<std::string>& args,
                       const fs::path& root) {
    const std::string sub = "doctor";
        auto script = signing_doctor_script(root);
        if (!fs::exists(script)) {
            std::cerr << "pulp ship doctor: missing " << script.string() << "\n";
            return 1;
        }
        std::string cmd = "/bin/bash " + shell_quote(script.string());
        for (size_t i = 1; i < args.size(); ++i)
            cmd += " " + shell_quote(args[i]);
        return run(cmd);
}

    // ── sign ────────────────────────────────────────────────────────────────
static int ship_sign(const std::vector<std::string>& args,
                       const fs::path& root, const fs::path& build_dir) {
    const std::string sub = "sign";
        std::string identity, target, keystore_path, key_alias, store_pass, key_pass;
        std::string sign_path;  // --path: sign one explicit desktop artifact (not .pkg)
        std::string entitlements = default_entitlements(root).string();
        bool allow_tracing = false;  // override the PULP_TRACING ship guard
        bool allow_dev_build = false; // override the PULP_DEV_BUILD ship guard
        bool skip_artifact_scan = false; // override the release-artifact marker scan
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--identity") {
                if (!take_ship_value(args, i, sub, args[i], identity)) return 2;
            } else if (args[i] == "--allow-tracing") {
                allow_tracing = true;
            } else if (args[i] == "--allow-dev-build") {
                allow_dev_build = true;
            } else if (args[i] == "--skip-artifact-scan") {
                skip_artifact_scan = true;
            } else if (args[i] == "--path") {
                if (!take_ship_value(args, i, sub, args[i], sign_path)) return 2;
            } else if (args[i] == "--entitlements") {
                if (!take_ship_value(args, i, sub, args[i], entitlements)) return 2;
            } else if (args[i] == "--target") {
                if (!take_ship_value(args, i, sub, args[i], target)) return 2;
            } else if (args[i] == "--keystore") {
                if (!take_ship_value(args, i, sub, args[i], keystore_path)) return 2;
            } else if (args[i] == "--key-alias") {
                if (!take_ship_value(args, i, sub, args[i], key_alias)) return 2;
            } else if (args[i] == "--store-pass") {
                if (!take_ship_value(args, i, sub, args[i], store_pass)) return 2;
            } else if (args[i] == "--key-pass") {
                if (!take_ship_value(args, i, sub, args[i], key_pass)) return 2;
            } else {
                return unknown_ship_arg(sub, args[i]);
            }
        }

        // Refuse to sign a PULP_TRACING=ON build unless explicitly allowed —
        // signing is the first step toward distributing an artifact.
        if (int rc = enforce_no_tracing({build_dir, fs::path(sign_path)},
                                        allow_tracing);
            rc != 0) {
            return rc;
        }
        // The same for a dev build: its editor reads the source tree. An
        // explicit --path names an artifact built elsewhere, so the build dir
        // being a dev build says nothing about what is signed.
        if (sign_path.empty()) {
            if (int rc = enforce_no_dev_build(build_dir, allow_dev_build); rc != 0) {
                return rc;
            }
        }

        if (target == "android") {
            keystore_path = ship_config(keystore_path, "", "signing.android", "keystore");
            key_alias = ship_config(key_alias, "", "signing.android", "key_alias");
            store_pass = ship_config(store_pass, "ANDROID_STORE_PASS", "signing.android", "store_pass");
            key_pass = ship_config(key_pass, "ANDROID_KEY_PASS", "signing.android", "key_pass");

            if (keystore_path.empty()) {
                std::cerr << "Error: No Android keystore specified.\n\n";
                std::cerr << "  pulp ship sign --target android --keystore ~/keystores/release.jks --key-alias release\n\n";
                std::cerr << "  To create a release keystore:\n";
                std::cerr << "    keytool -genkey -v -keystore release.jks -keyalg RSA -keysize 2048 -validity 10000\n\n";
                std::cerr << "  To save for next time, add to ~/.pulp/config.toml:\n";
                std::cerr << "    [signing.android]\n";
                std::cerr << "    keystore  = \"~/keystores/release.jks\"\n";
                std::cerr << "    key_alias = \"release\"\n";
                std::cerr << "    store_pass = \"@env:ANDROID_STORE_PASS\"\n";
                return 1;
            }
            pulp::ship::AndroidKeystoreConfig ks;
            ks.keystore_path = keystore_path;
            ks.key_alias = key_alias.empty() ? "key0" : key_alias;
            ks.store_password = store_pass;
            ks.key_password = key_pass;

            auto artifacts = root / "artifacts";
            int signed_count = 0;
            if (fs::exists(artifacts)) {
                for (auto& entry : fs::directory_iterator(artifacts)) {
                    auto ext = entry.path().extension().string();
                    if (ext == ".apk") {
                        std::cout << "Signing " << entry.path().filename().string() << "...\n";
                        auto aligned = entry.path().parent_path()
                            / (entry.path().stem().string() + "-aligned.apk");
                        if (pulp::ship::zipalign_apk(entry.path(), aligned)) {
                            fs::rename(aligned, entry.path());
                            if (pulp::ship::sign_apk(entry.path(), ks)) ++signed_count;
                            else std::cerr << "  Sign FAILED\n";
                        } else {
                            std::cerr << "  zipalign FAILED\n";
                        }
                    } else if (ext == ".aab") {
                        std::cout << "Signing " << entry.path().filename().string() << "...\n";
                        if (pulp::ship::sign_aab(entry.path(), ks)) ++signed_count;
                        else std::cerr << "  Sign FAILED\n";
                    }
                }
            }
            std::cout << "Signed " << signed_count << " Android artifacts.\n";
            return signed_count > 0 ? 0 : 1;
        }

        // Desktop signing (macOS/Windows) — fall back to config
        identity = ship_config(identity, "PULP_SIGN_IDENTITY", "signing.apple", "identity");

        if (identity.empty()) {
            std::cerr << "Error: No signing identity specified.\n\n";
            std::cerr << "  pulp ship sign --identity \"Developer ID Application: Your Name (TEAMID)\"\n\n";
            std::cerr << "  To find your identity:\n";
#ifdef __APPLE__
            std::cerr << "    security find-identity -v -p codesigning\n";
            std::cerr << "    Or: Keychain Access → My Certificates\n\n";
#else
            std::cerr << "    Check your certificate store for a code signing certificate.\n\n";
#endif
            std::cerr << "  To save for next time, add to ~/.pulp/config.toml:\n";
            std::cerr << "    [signing.apple]\n";
            std::cerr << "    identity = \"Developer ID Application: Your Name (TEAMID)\"\n\n";
            std::cerr << "  Or run: pulp config set signing.apple.identity \"Developer ID Application: ...\"\n";
            return 1;
        }

        // An ad hoc or Apple Development signature only lets a host on this
        // machine load the bundle, so a dev-shared build may take one. Any
        // other identity signs for distribution, which cmd_ship() has already
        // pointed at the static build-ship/. Ad hoc signing needs no keychain,
        // so it skips the signing-keychain preflight.
        const bool local_identity = pulp::cli::is_local_signing_identity(identity);
        const bool ad_hoc = identity == "-";
        if (!local_identity) {
            if (int rc = refuse_dev_shared_build(build_dir); rc != 0)
                return rc;
        }

        // --path: sign exactly one artifact instead of auto-scanning the
        // build dirs. This is the composable primitive behind the one-off
        // "I built an app/DMG and want to hand it to a friend" flow — point
        // it at a standalone `.app`, `.dmg`, `.exe`, or a single plugin bundle.
        // `.pkg` installers are signed at creation time (`productsign` via
        // `create_pkg`'s signing_identity), not here, so reject them with a
        // pointer rather than producing a broken signature.
        if (!sign_path.empty()) {
            if (!fs::exists(sign_path)) {
                std::cerr << "pulp ship sign: --path not found: " << sign_path << "\n";
                return 1;
            }
            auto ext = fs::path(sign_path).extension().string();
            if (ext == ".pkg") {
                std::cerr << "pulp ship sign: .pkg installers are signed when created"
                             " — pass a Developer ID Installer identity to\n"
                             "  `pulp ship package` / `create_pkg`, not `sign --path`.\n";
                return 1;
            }
            if (int rc = enforce_no_development_runtimes({fs::path(sign_path)}, local_identity);
                rc != 0)
                return rc;
            const bool is_disk_image = (ext == ".dmg");
            if (!is_disk_image) {
                if (int rc = enforce_jit_entitlement(build_dir, fs::path(entitlements),
                                                     {fs::path(sign_path)});
                    rc != 0)
                    return rc;
            }
            if (int rc = enforce_release_artifact_scan(build_dir, {fs::path(sign_path)},
                                                       skip_artifact_scan, sub);
                rc != 0)
                return rc;
#ifdef __APPLE__
            if (!ad_hoc && !run_signing_preflight(root))
                return 1;
#endif
            // Hardened runtime + secure timestamp are mandatory for
            // notarization. Entitlements only apply to executables, so we
            // only attach them for app/plugin bundles, never a `.dmg`.
            std::cout << "Signing " << fs::path(sign_path).filename().string() << "...\n";
            bool ok = pulp::ship::codesign(
                sign_path, identity, is_disk_image ? "" : entitlements);
            if (!ok) {
                std::cerr << "  FAILED to sign " << sign_path << "\n";
                return 1;
            }
            std::cout << "Signed " << sign_path << "\n";
            return 0;
        }

        std::vector<fs::path> bundles;
        for (auto dir_name : {"VST3", "CLAP", "AU"}) {
            auto dir = build_dir / dir_name;
            if (!fs::exists(dir)) continue;
            for (auto& entry : fs::directory_iterator(dir)) {
                auto ext = entry.path().extension().string();
                if (ext == ".vst3" || ext == ".clap" || ext == ".component") {
                    bundles.push_back(entry.path());
                }
            }
        }
        if (bundles.empty()) {
            std::cerr << "No plugin bundles found to sign. Run `pulp build` first.\n";
            return 1;
        }
        if (int rc = enforce_no_development_runtimes(bundles, local_identity); rc != 0)
            return rc;
        if (int rc = enforce_release_artifact_scan(build_dir, bundles, skip_artifact_scan, sub);
            rc != 0)
            return rc;
        if (int rc = enforce_jit_entitlement(build_dir, fs::path(entitlements), bundles); rc != 0)
            return rc;

#ifdef __APPLE__
        if (!ad_hoc && !run_signing_preflight(root))
            return 1;
#endif

        int signed_count = 0;
        for (const auto& bundle : bundles) {
            std::cout << "Signing " << bundle.filename().string() << "...\n";
            if (pulp::ship::codesign(bundle.string(), identity, entitlements)) {
                ++signed_count;
            } else {
                std::cerr << "  FAILED\n";
            }
        }
        std::cout << "Signed " << signed_count << " bundles.\n";
        return signed_count > 0 ? 0 : 1;
}

    // ── package ─────────────────────────────────────────────────────────────
struct InspectorPackageEvidence {
    pulp::cli::inspector_shipping::Report report;
    fs::path path;
};

class ScopedOutputCapture {
public:
    ScopedOutputCapture(std::ostream& stream, std::streambuf* replacement)
        : stream_(stream), original_(stream.rdbuf(replacement)) {}
    ~ScopedOutputCapture() { stream_.rdbuf(original_); }
    ScopedOutputCapture(const ScopedOutputCapture&) = delete;
    ScopedOutputCapture& operator=(const ScopedOutputCapture&) = delete;

private:
    std::ostream& stream_;
    std::streambuf* original_;
};

static bool inspector_acknowledgements_match(
    const pulp::cli::inspector_shipping::Report& report,
    bool ship_inspector, bool ship_inspector_runtime_eval,
    std::string_view command) {
    if (report.ships_inspector != ship_inspector) {
        std::cerr << command
                  << ": inspector manifest/acknowledgement mismatch; an intentional "
                     "endpoint requires --ship-inspector and an ordinary artifact must "
                     "not pass it\n";
        return false;
    }
    if (report.ships_runtime_eval != ship_inspector_runtime_eval) {
        std::cerr << command
                  << ": runtime.eval requires the distinct unsafe "
                     "--ship-inspector-runtime-eval acknowledgement; --ship-inspector "
                     "does not imply it\n";
        return false;
    }
    if (ship_inspector_runtime_eval && !ship_inspector) {
        std::cerr << command
                  << ": --ship-inspector-runtime-eval also requires --ship-inspector\n";
        return false;
    }
    return true;
}

#if defined(__APPLE__)
static std::vector<fs::path> find_standalone_apps(
    const fs::path& build_dir, std::string_view product_filter) {
    std::vector<fs::path> apps;
    const auto add_apps_in = [&](const fs::path& dir) {
        if (!fs::exists(dir)) return;
        for (const auto& entry : fs::directory_iterator(dir)) {
            if (entry.path().extension() != ".app") continue;
            if (!product_filter.empty() &&
                entry.path().stem().string() != product_filter) continue;
            apps.push_back(entry.path());
        }
    };
    add_apps_in(build_dir / "Standalone");
    if (fs::exists(build_dir / "examples")) {
        for (const auto& example : fs::directory_iterator(build_dir / "examples")) {
            if (example.is_directory()) add_apps_in(example.path());
        }
    }
    std::sort(apps.begin(), apps.end());
    apps.erase(std::unique(apps.begin(), apps.end()), apps.end());
    return apps;
}
#endif

static int ship_package_impl(const std::vector<std::string>& args,
                             const fs::path& root, const fs::path& build_dir,
                             InspectorPackageEvidence& evidence) {
    const std::string sub = "package";
        auto artifacts = root / "artifacts";
        fs::create_directories(artifacts);

        std::string version, target, keystore_path, key_alias, store_pass, key_pass, abi_arg;
        std::string installer_identity;  // Developer ID Installer (macOS .pkg signing)
        // Developer ID Application identity and entitlements for re-signing the
        // stripped copy of a bundle `pulp ship sign` already signed.
        std::string identity, entitlements;
        bool keep_symbols = false;
        std::string format;        // Linux: "appimage" selects the AppImage packager
        std::string binary_path;   // Linux AppImage: path to the standalone executable
        std::string icon_path;     // Linux AppImage: optional .png icon
        bool per_user = false, apk_only = false, aab_only = false;
        bool allow_tracing = false;  // override the PULP_TRACING ship guard
        bool allow_dev_build = false; // override the PULP_DEV_BUILD ship guard
        bool skip_artifact_scan = false; // override the release-artifact marker scan
        bool ship_inspector = false;
        bool ship_inspector_runtime_eval = false;
        // macOS packaging. DEFAULT: one component-selectable installer — a single
        // signed `.pkg` whose "Customize" pane lets the user install only the
        // formats they want (AU/VST3/CLAP/Standalone, all pre-checked). This is
        // how pro audio installers behave; users should never be forced to
        // install every format. Overrides: `--separate` emits a per-format `.pkg`
        // each (legacy), `--dmg` wraps each bundle as a disk image. `--pkg` is the
        // explicit form of the default.
        bool want_pkg = false, want_dmg = false, want_separate = false;
        // Scope discovery to one product's bundles. A build tree holds every
        // example's AU/VST3/CLAP; without this the installer bundles them all (one
        // choice per bundle, dozens of entries). `--product SuperConvolver` keeps
        // only bundles whose name matches, and names the installer after it.
        std::string product_filter;

        // Read version from CMakeLists.txt project(VERSION), falling back to SDK version
        auto cmake_ver = read_project_cmake_version(root);
        version = cmake_ver.empty() ? std::string(PULP_SDK_VERSION) : cmake_ver;

        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--version") {
                if (!take_ship_value(args, i, sub, args[i], version)) return 2;
            } else if (args[i] == "--target") {
                if (!take_ship_value(args, i, sub, args[i], target)) return 2;
            } else if (args[i] == "--keystore") {
                if (!take_ship_value(args, i, sub, args[i], keystore_path)) return 2;
            } else if (args[i] == "--key-alias") {
                if (!take_ship_value(args, i, sub, args[i], key_alias)) return 2;
            } else if (args[i] == "--store-pass") {
                if (!take_ship_value(args, i, sub, args[i], store_pass)) return 2;
            } else if (args[i] == "--key-pass") {
                if (!take_ship_value(args, i, sub, args[i], key_pass)) return 2;
            } else if (args[i] == "--abi") {
                if (!take_ship_value(args, i, sub, args[i], abi_arg)) return 2;
            } else if (args[i] == "--installer-identity") {
                if (!take_ship_value(args, i, sub, args[i], installer_identity)) return 2;
            } else if (args[i] == "--identity") {
                if (!take_ship_value(args, i, sub, args[i], identity))
                    return 2;
            } else if (args[i] == "--entitlements") {
                if (!take_ship_value(args, i, sub, args[i], entitlements))
                    return 2;
            } else if (args[i] == "--format") {
                if (!take_ship_value(args, i, sub, args[i], format)) return 2;
            } else if (args[i] == "--binary") {
                if (!take_ship_value(args, i, sub, args[i], binary_path)) return 2;
            } else if (args[i] == "--icon") {
                if (!take_ship_value(args, i, sub, args[i], icon_path)) return 2;
            } else if (args[i] == "--product") {
                if (!take_ship_value(args, i, sub, args[i], product_filter)) return 2;
            } else if (args[i] == "--apk-only")
                apk_only = true;
            else if (args[i] == "--aab-only") aab_only = true;
            else if (args[i] == "--per-user") per_user = true;
            else if (args[i] == "--pkg") want_pkg = true;
            else if (args[i] == "--dmg") want_dmg = true;
            else if (args[i] == "--separate") want_separate = true;
            else if (args[i] == "--keep-symbols")
                keep_symbols = true;
            else if (args[i] == "--allow-tracing") allow_tracing = true;
            else if (args[i] == "--allow-dev-build")
                allow_dev_build = true;
            else if (args[i] == "--skip-artifact-scan")
                skip_artifact_scan = true;
            else if (args[i] == "--ship-inspector") ship_inspector = true;
            else if (args[i] == "--ship-inspector-runtime-eval")
                ship_inspector_runtime_eval = true;
            else return unknown_ship_arg(sub, args[i]);
        }

        (void)keep_symbols; // macOS plug-in packaging only

        // Refuse to package a PULP_TRACING=ON build unless explicitly allowed.
        if (int rc = enforce_no_tracing({build_dir, fs::path(binary_path)},
                                        allow_tracing);
            rc != 0) {
            return rc;
        }
        if (int rc = enforce_no_dev_build(build_dir, allow_dev_build); rc != 0) {
            return rc;
        }

        std::vector<std::pair<fs::path, std::string>> inspector_artifacts;
#if defined(__linux__)
        if (format == "appimage" && !binary_path.empty())
            inspector_artifacts.emplace_back(binary_path,
                product_filter.empty() ? fs::path(binary_path).filename().string()
                                       : product_filter);
        if (!binary_path.empty()) {
            if (int rc = enforce_release_artifact_scan(build_dir, {fs::path(binary_path)},
                                                       skip_artifact_scan, sub);
                rc != 0)
                return rc;
        }
#endif
#if defined(__APPLE__)
        const auto standalone_apps = find_standalone_apps(build_dir, product_filter);
        std::vector<fs::path> selected_macos_artifacts = standalone_apps;
        for (auto dir_name : {"VST3", "CLAP", "AU"}) {
            const auto dir = build_dir / dir_name;
            if (!fs::exists(dir))
                continue;
            for (const auto& entry : fs::directory_iterator(dir)) {
                const auto ext = entry.path().extension().string();
                if (ext != ".vst3" && ext != ".clap" && ext != ".component")
                    continue;
                if (!product_filter.empty() && entry.path().stem().string() != product_filter)
                    continue;
                selected_macos_artifacts.push_back(entry.path());
            }
        }
        // Inspect exactly the inputs this invocation selected, after product
        // filtering and before creating a DMG/pkg or invoking a packager.
        if (target != "android") {
            if (int rc = enforce_no_development_runtimes(selected_macos_artifacts); rc != 0)
                return rc;
            if (int rc = enforce_release_artifact_scan(build_dir, selected_macos_artifacts,
                                                       skip_artifact_scan, sub);
                rc != 0)
                return rc;
        }
        if (target != "android") {
            const auto validator_env =
                pulp::cli::mac_runtime::make_default_env();
            for (const auto& app : standalone_apps) {
                const auto executable =
                    pulp::cli::mac_runtime::resolve_standalone_executable(
                        app, validator_env);
                if (executable.empty()) {
                    std::cerr << "pulp ship package: could not resolve "
                                 "CFBundleExecutable for inspector evidence scan: "
                              << app << "\n";
                    return 2;
                }
                inspector_artifacts.emplace_back(
                    executable, app.stem().string());
            }
        }
#endif
        std::vector<pulp::cli::inspector_shipping::Report> artifact_reports;
        artifact_reports.reserve(inspector_artifacts.size());
        for (const auto& [artifact, product_name] : inspector_artifacts) {
            auto artifact_report =
                pulp::cli::inspector_shipping::load_exact_artifact_report(
                    artifact, artifact.parent_path(), product_name);
            if (!artifact_report.complete) {
                std::cerr << "pulp ship package: " << artifact_report.error << "\n";
                return 2;
            }
            artifact_reports.push_back(std::move(artifact_report));
        }
        const auto inspector_report =
            pulp::cli::inspector_shipping::combine_reports(
                std::move(artifact_reports));
        if (!inspector_report.complete) {
            std::cerr << "pulp ship package: " << inspector_report.error << "\n";
            return 2;
        }
        if (!inspector_acknowledgements_match(
                inspector_report, ship_inspector, ship_inspector_runtime_eval,
                "pulp ship package")) {
            return 2;
        }
        if (!inspector_artifacts.empty()) {
            const auto capability_evidence =
                artifacts / "inspector-capability-package-input.json";
            if (!pulp::cli::inspector_shipping::write_evidence(
                    capability_evidence, inspector_report, "package-input")) {
                std::cerr << "pulp ship package: could not write inspector capability evidence\n";
                return 1;
            }
            evidence.path = capability_evidence;
        }
        evidence.report = inspector_report;

        if (apk_only && aab_only) {
            std::cerr << "Error: --apk-only and --aab-only are mutually exclusive.\n";
            return 1;
        }
        if (want_pkg && want_dmg) {
            std::cerr << "Error: --pkg and --dmg are mutually exclusive — pass one per "
                         "invocation (item 7.5 picks per artifact, not both at once).\n";
            return 1;
        }

        if (target == "android") {
            auto android_dir = root / "android";
            if (!fs::exists(android_dir / "build.gradle.kts")
                && !fs::exists(android_dir / "build.gradle")) {
                std::cerr << "No android/ project found. Run `pulp create --targets android` first.\n";
                return 1;
            }

            std::vector<std::string> abis;
            if (abi_arg == "all") abis = {"arm64-v8a", "x86_64", "armeabi-v7a"};
            else if (!abi_arg.empty()) abis = {abi_arg};
            else abis = {"arm64-v8a"};

            // Resolve keystore from CLI flags, env vars, or config.toml
            keystore_path = ship_config(keystore_path, "", "signing.android", "keystore");
            key_alias = ship_config(key_alias, "", "signing.android", "key_alias");
            store_pass = ship_config(store_pass, "ANDROID_STORE_PASS", "signing.android", "store_pass");
            key_pass = ship_config(key_pass, "ANDROID_KEY_PASS", "signing.android", "key_pass");

            std::unique_ptr<pulp::ship::AndroidKeystoreConfig> ks;
            if (!keystore_path.empty()) {
                ks = std::make_unique<pulp::ship::AndroidKeystoreConfig>();
                ks->keystore_path = keystore_path;
                ks->key_alias = key_alias.empty() ? "key0" : key_alias;
                ks->store_password = store_pass;
                ks->key_password = key_pass;
            }

            bool build_apk = !aab_only, build_aab = !apk_only;
            std::cout << "Building Android package...\n";
            auto result = pulp::ship::build_android_package(
                android_dir, abis, ks.get(), build_aab, build_apk);

            if (!result.success) {
                std::cerr << "Android build failed: " << result.error << "\n";
                return 1;
            }

            if (!result.apk_path.empty()) {
                auto dest = artifacts / result.apk_path.filename();
                fs::copy_file(result.apk_path, dest, fs::copy_options::overwrite_existing);
                std::cout << "  APK: " << dest.string() << "\n";
            }
            if (!result.aab_path.empty()) {
                auto dest = artifacts / result.aab_path.filename();
                fs::copy_file(result.aab_path, dest, fs::copy_options::overwrite_existing);
                std::cout << "  AAB: " << dest.string() << "\n";
            }
            std::cout << "Android package created in " << artifacts.string() << "\n";
            return 0;
        }

#ifdef _WIN32
        // Windows: use NSIS installer
        if (std::system("where makensis >nul 2>&1") != 0) {
            std::cerr << "Error: makensis not found on PATH\n";
            std::cerr << "  Install NSIS from https://nsis.sourceforge.io/\n";
            std::cerr << "  Then add its directory to PATH\n";
            return 1;
        }

        std::string product_name;
        pulp::ship::InstallerConfig config;
        config.version = version;
        config.per_user_install = per_user;

        for (auto dir_name : {"VST3", "CLAP"}) {
            auto dir = build_dir / dir_name;
            if (!fs::exists(dir)) continue;
            std::string format_lower = dir_name;
            for (auto& c : format_lower) c = static_cast<char>(std::tolower(c));

            for (auto& entry : fs::directory_iterator(dir)) {
                auto ext = entry.path().extension().string();
                if (ext == ".vst3" || ext == ".clap") {
                    if (product_name.empty())
                        product_name = entry.path().stem().string();
                    config.plugins.push_back({
                        entry.path().string(), "", format_lower
                    });
                }
            }
        }

        if (config.plugins.empty()) {
            std::cerr << "Error: no plugins found in " << build_dir.string() << "\n";
            return 1;
        }

        config.product_name = product_name;
        config.publisher = "Pulp";
        config.output_path = (artifacts / (product_name + "-" + version + "-setup.exe")).string();

        auto license = root / "LICENSE.md";
        if (fs::exists(license)) config.license_path = license.string();

        std::cout << "Creating NSIS installer for " << product_name << "...\n";
        if (pulp::ship::create_nsis_installer(config)) {
            std::cout << "  Created " << config.output_path << "\n";
        } else {
            std::cerr << "  FAILED to create installer\n";
            return 1;
        }
        return 0;
#else
        // macOS / Linux. On macOS we honor the per-artifact selection:
        // `.pkg` for AU/VST3/CLAP plugin bundles, `.dmg` for `.app`
        // standalones. `--pkg` and `--dmg` flags override the per-artifact
        // default for the entire run (e.g. `--dmg` wraps even plugin bundles
        // in a disk image when that's explicitly requested, useful for the
        // "drag to Plug-Ins" distribution pattern).
#if defined(__linux__)
        // Linux: produce a real `.deb` from the plugin bundles via the
        // first-party helper in ship/platform/linux/package_linux.cpp. The
        // macOS pkgbuild/dmg path below is Apple-only (`pkgbuild`/`hdiutil`
        // don't exist on Linux), so falling through to it previously yielded
        // nothing usable. `.tar.gz` is the fallback when that fails.
        {
            // AppImage path (`--format appimage`): wraps a standalone
            // executable, not the plugin bundles. The caller points at the
            // built binary with `--binary` (the plugin-centric build_dir has no
            // standardized standalone location to auto-discover).
            if (format == "appimage") {
                if (binary_path.empty() || !fs::exists(binary_path)) {
                    std::cerr << "Error: --format appimage needs --binary <path-to-standalone-executable>"
                              << (binary_path.empty() ? "" : " (not found: " + binary_path + ")") << "\n";
                    return 1;
                }
                std::string app_name = fs::path(binary_path).filename().string();
                auto out = artifacts / (app_name + "-" + version + "-" +
                                        pulp::ship::debian_architecture() + ".AppImage");
                std::cout << "Packaging " << app_name << " (Linux → AppImage)...\n";
                if (pulp::ship::create_appimage(app_name, version, binary_path,
                                                out.string(), icon_path)) {
                    std::cout << "  Created " << out.string() << "\n";
                    return 0;
                }
                std::cerr << "  AppImage creation failed (is appimagetool installed?)\n";
                return 1;
            }

            // One list drives both the release scan and the packagers, so the
            // scanned bytes are exactly the packaged bytes.
            const auto selected_linux_artifacts =
                pulp::cli::linux_package_bundles(build_dir, product_filter);
            if (selected_linux_artifacts.empty()) {
                std::cerr << "Error: no VST3/CLAP/LV2 plugins found in "
                          << build_dir.string() << "\n";
                return 1;
            }
            const std::string product_name = selected_linux_artifacts.front().stem().string();
            std::vector<std::string> linux_bundle_args;
            for (const auto& bundle : selected_linux_artifacts)
                linux_bundle_args.push_back(bundle.string());

            if (int rc = enforce_release_artifact_scan(build_dir, selected_linux_artifacts,
                                                       skip_artifact_scan, sub);
                rc != 0)
                return rc;

            auto deb_path = artifacts / (product_name + "-" + version + ".deb");
            std::cout << "Packaging " << product_name << " (Linux → .deb)...\n";
            std::string deb_message;
            if (pulp::ship::create_deb(product_name, version, build_dir.string(), deb_path.string(),
                                       "Pulp", linux_bundle_args, &deb_message)) {
                if (!deb_message.empty())
                    std::cerr << "  Warning: " << deb_message << "\n";
                std::cout << "  Created " << deb_path.string() << "\n";
                return 0;
            }

            std::cerr << "  .deb creation failed: " << deb_message
                      << "\n  Writing a .tar.gz instead\n";
            auto tar_path = artifacts / (product_name + "-" + version + ".tar.gz");
            if (pulp::ship::create_tar_gz(product_name, build_dir.string(), tar_path.string(),
                                          linux_bundle_args)) {
                std::cout << "  Created " << tar_path.string() << "\n";
                return 0;
            }
            std::cerr << "  FAILED to create Linux package\n";
            return 1;
        }
#endif  // __linux__

#if defined(__APPLE__)
        int pkg_count = 0, dmg_count = 0, failed_count = 0;

        // Resolve the Developer ID Installer identity for flat-package
        // signing. Apple's installer-distribution flow requires the `.pkg`
        // itself to be signed (separate from the Developer ID *Application*
        // identity that signs the bundles), or notarization rejects it. When
        // none is configured we build an unsigned `.pkg` as before; `release`
        // then declines to notarize it rather than submitting garbage.
        installer_identity = ship_config(installer_identity, "PULP_INSTALLER_IDENTITY",
                                         "signing.apple", "installer_identity");

        // Plug-in bundles ship as stripped, re-signed copies staged outside the
        // build tree; see ship_bundle_strip.hpp. The staging tree is removed on
        // every exit from this block.
        pulp::cli::ShipStripOptions strip_options;
        strip_options.identity =
            ship_config(identity, "PULP_SIGN_IDENTITY", "signing.apple", "identity");
        strip_options.entitlements = entitlements;
        strip_options.symbols_dir = artifacts / "symbols";
        bool preflight_passed = false;
        strip_options.signing_preflight = [&] {
            if (!preflight_passed)
                preflight_passed = run_signing_preflight(root);
            return preflight_passed;
        };
        const auto strip_staging =
            fs::temp_directory_path() /
            ("pulp-ship-strip-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        struct RemoveTree {
            fs::path path;
            ~RemoveTree() {
                std::error_code ec;
                fs::remove_all(path, ec);
            }
        } strip_staging_cleanup{strip_staging};

#ifdef __APPLE__
        // Components collected for the DEFAULT single, component-selectable
        // installer (a "Customize" pane lets the user pick formats).
        std::vector<pulp::ship::InstallComponent> combined;
        std::string product_name;

        // Standalone `.app`: a choice in the combined installer (→ /Applications),
        // or its own `.dmg` when --dmg. Discover it from the conventional
        // build/Standalone dir AND (there is no enforced convention, and examples
        // build the standalone under their own dir) from build/examples/*/. Dedup
        // by path so an app present in both isn't packaged twice.
        for (auto& app : standalone_apps) {
            auto name = app.stem().string();
            product_name = name;
            if (want_dmg) {
                auto dmg_path = artifacts / (name + "-" + version + ".dmg");
                std::cout << "Packaging " << name << " (Standalone .app → .dmg)...\n";
                if (pulp::ship::create_dmg(app.string(), dmg_path.string(), name))
                    ++dmg_count;
                else {
                    std::cerr << "  FAILED to create .dmg for " << name << "\n";
                    ++failed_count;
                }
            } else {
                combined.push_back({app.string(), "/Applications", "Standalone App"});
            }
        }
#endif

        for (auto dir_name : {"VST3", "CLAP", "AU"}) {
            auto dir = build_dir / dir_name;
            if (!fs::exists(dir)) continue;
            std::string format_lower = dir_name;
            for (auto& c : format_lower) c = static_cast<char>(std::tolower(c));

            for (auto& entry : fs::directory_iterator(dir)) {
                auto ext = entry.path().extension().string();
                if (ext != ".vst3" && ext != ".clap" && ext != ".component") continue;

                auto name = entry.path().stem().string();
                if (!product_filter.empty() && name != product_filter) continue;

                fs::path ship_path = entry.path();
                if (!keep_symbols) {
                    auto staged = pulp::cli::stage_stripped_bundle(entry.path(), strip_staging,
                                                                   strip_options);
                    if (!staged)
                        return 1;
                    ship_path = *staged;
                }

#ifdef __APPLE__
                // Plugin bundle → .dmg ONLY when the user explicitly
                // asked. Default + --pkg both produce .pkg.
                if (want_dmg) {
                    auto dmg_name = name + "-" + dir_name + "-" + version + ".dmg";
                    auto dmg_path = artifacts / dmg_name;
                    std::cout << "Packaging " << name << " (" << dir_name
                              << " → .dmg)...\n";
                    if (pulp::ship::create_dmg(ship_path.string(), dmg_path.string(),
                                               name + " " + dir_name)) {
                        ++dmg_count;
                    } else {
                        std::cerr << "  FAILED to create .dmg\n";
                        ++failed_count;
                    }
                    continue;
                }
#endif

                product_name = name;
                std::string install_loc = "/Library/Audio/Plug-Ins/";
                std::string title = dir_name;
                if (ext == ".vst3") { install_loc += "VST3"; title = "VST3"; }
                else if (ext == ".clap") { install_loc += "CLAP"; title = "CLAP"; }
                else { install_loc += "Components"; title = "Audio Unit (AU)"; }

                if (!want_separate) {
                    // DEFAULT: collect as one toggleable choice in the combined,
                    // component-selectable installer built after this loop.
                    combined.push_back({ship_path.string(), install_loc, title});
                    continue;
                }
                // --separate (legacy): one signed `.pkg` per format.
                auto pkg_path = artifacts / (name + "-" + dir_name + "-" + version + ".pkg");
                std::cout << "Packaging " << name << " (" << dir_name << " → .pkg"
                          << (installer_identity.empty() ? "" : ", signed") << ")...\n";
                std::string cmd =
                    "pkgbuild --component " + shell_quote(ship_path.string()) + " --identifier " +
                    shell_quote("com.pulp." + name + "." + format_lower) + " --version " +
                    shell_quote(version) + " --install-location " + shell_quote(install_loc);
                if (!installer_identity.empty())
                    cmd += " --sign " + shell_quote(installer_identity);
                cmd += " " + shell_quote(pkg_path.string()) + " 2>/dev/null";
                if (run(cmd) == 0) ++pkg_count;
                else {
                    std::cerr << "  FAILED\n";
                    ++failed_count;
                }
            }
        }

        // DEFAULT: one component-selectable installer (Customize pane) with every
        // built format as a pre-checked, user-toggleable choice.
        if (!combined.empty() && !product_name.empty()) {
            auto pkg_path = artifacts / (product_name + "-" + version + ".pkg");
            std::cout << "Packaging " << product_name << " (component-selectable installer, "
                      << combined.size() << " formats"
                      << (installer_identity.empty() ? "" : ", signed") << ")...\n";
            if (pulp::ship::create_combined_pkg(combined, pkg_path.string(),
                    "com.pulp." + product_name, version, installer_identity))
                ++pkg_count;
            else {
                std::cerr << "  FAILED to create combined installer\n";
                ++failed_count;
            }
        }
        std::cout << "Created " << pkg_count << " .pkg and " << dmg_count
                  << " .dmg artifacts in " << artifacts.string() << "\n";
        // An installer that failed, or a run that found nothing to package,
        // is a failed `package`: `release` and scripts key off the exit code.
        if (failed_count > 0) {
            std::cerr << "Error: " << failed_count
                      << " installer(s) failed to build; see the FAILED lines above.\n";
            return 1;
        }
        if (pkg_count + dmg_count == 0) {
            std::cerr << "Error: nothing to package: no plugin bundles or standalone apps "
                         "were found under "
                      << build_dir.string() << "\n";
            return 1;
        }
        return 0;
#else
        std::cerr << "Error: `pulp ship package` has no packager for this "
                     "platform (supported: macOS, Windows, Linux)\n";
        return 1;
#endif  // __APPLE__
#endif  // _WIN32 else
}

static int ship_package(const std::vector<std::string>& args,
                        const fs::path& root, const fs::path& build_dir) {
    const bool json_output =
        std::find(args.begin(), args.end(), "--json") != args.end();
    std::vector<std::string> package_args;
    package_args.reserve(args.size());
    std::copy_if(args.begin(), args.end(), std::back_inserter(package_args),
                 [](const std::string& arg) { return arg != "--json"; });

    InspectorPackageEvidence evidence;
    std::ostringstream human_output;
    std::ostringstream error_output;
    int result = 0;
    if (json_output) {
        {
            ScopedOutputCapture capture_stdout(std::cout, human_output.rdbuf());
            ScopedOutputCapture capture_stderr(std::cerr, error_output.rdbuf());
            ScopedStdoutRedirect process_output(true);
            result = ship_package_impl(package_args, root, build_dir, evidence);
        }
    } else {
        result = ship_package_impl(package_args, root, build_dir, evidence);
    }
    if (json_output) {
        if (result == 0) {
            std::cout << "{\"inspector_capabilities\": " << evidence.report.json
                      << ", \"evidence\": "
                      << pulp::cli::json_string(evidence.path.string())
                      << "}\n";
        } else {
            auto message = error_output.str();
            if (message.empty()) message = human_output.str();
            std::cout << "{\"error\": " << pulp::cli::json_string(message)
                      << ", \"exit_code\": " << result << "}\n";
        }
    }
    return result;
}

    // ── check ───────────────────────────────────────────────────────────────
static int ship_check(const std::vector<std::string>& args,
                       const fs::path& root, const fs::path& build_dir) {
    const std::string sub = "check";
        std::string target;
        bool json_output = false;
        bool skip_artifact_scan = false; // report signing only; skip the marker scan
        for (size_t i = 1; i < args.size(); ++i)
            if (args[i] == "--target") {
                if (!take_ship_value(args, i, sub, args[i], target)) return 2;
            } else if (args[i] == "--json") {
                json_output = true;
            } else if (args[i] == "--skip-artifact-scan") {
                skip_artifact_scan = true;
            } else {
                return unknown_ship_arg(sub, args[i]);
            }

        const auto inspector_report = target == "android"
            ? pulp::cli::inspector_shipping::empty_report()
            : pulp::cli::inspector_shipping::load_artifact_report(build_dir);
        if (!inspector_report.complete) {
            std::cerr << "pulp ship check: " << inspector_report.error << "\n";
            return 2;
        }
        std::vector<std::pair<std::string, bool>> checked_artifacts;
        // The release-artifact scan's verdict over the desktop bundles:
        // "clean", "forbidden-marker", "overridden" (--skip-artifact-scan) or
        // "skipped" (nothing applied, or an Android check).
        std::string artifact_scan_status = "skipped";
        const auto emit_json = [&] {
            std::cout << "{\"inspector_capabilities\": "
                      << inspector_report.json << ",\"artifacts\":[";
            for (std::size_t i = 0; i < checked_artifacts.size(); ++i) {
                if (i != 0) std::cout << ",";
                std::cout << "{\"name\":"
                          << pulp::cli::json_string(checked_artifacts[i].first)
                          << ",\"signed\":"
                          << (checked_artifacts[i].second ? "true" : "false") << "}";
            }
            std::cout << "],\"artifact_scan\":" << pulp::cli::json_string(artifact_scan_status)
                      << "}\n";
        };

        if (target == "android") {
            auto art_dir = root / "artifacts";
            if (!fs::exists(art_dir)) {
                std::cerr << "No artifacts/ directory. Run `pulp ship package --target android` first.\n";
                return 1;
            }
            for (auto& entry : fs::directory_iterator(art_dir)) {
                auto ext = entry.path().extension().string();
                if (ext == ".apk" || ext == ".aab") {
                    auto info = pulp::ship::check_android_signing(entry.path());
                    checked_artifacts.emplace_back(
                        entry.path().filename().string(), info.is_signed);
                    if (!json_output && info.is_signed) {
                        std::cout << entry.path().filename().string() << ": ";
                        std::cout << "signed";
                        if (ext == ".apk") {
                            if (info.v2_signed) std::cout << " v2";
                            if (info.v3_signed) std::cout << " v3";
                        }
                        if (!info.signer_cn.empty()) std::cout << " (" << info.signer_cn << ")";
                        std::cout << "\n";
                    } else if (!json_output) {
                        std::cout << entry.path().filename().string()
                                  << ": unsigned\n";
                    }
                }
            }
            if (json_output) emit_json();
            return 0;
        }

        std::vector<fs::path> bundles;
        for (auto dir_name : {"VST3", "CLAP", "AU"}) {
            auto dir = build_dir / dir_name;
            if (!fs::exists(dir)) continue;
            for (auto& entry : fs::directory_iterator(dir)) {
                auto ext = entry.path().extension().string();
                if (ext == ".vst3" || ext == ".clap" || ext == ".component") {
                    bundles.push_back(entry.path());
                    auto info = pulp::ship::check_codesign(entry.path().string());
                    checked_artifacts.emplace_back(
                        entry.path().filename().string(), info.is_valid);
                    if (!json_output)
                        std::cout << entry.path().filename().string() << ": "
                                  << (info.is_valid ? "signed" : "unsigned") << "\n";
                }
            }
        }
        // The same forbidden-marker scan sign and package run, over the same
        // bundles, so `check` reports what those steps would refuse. In JSON
        // mode its text is held back so stdout stays one document; a failing
        // scan's report then follows on stderr.
        std::ostringstream scan_report;
        int scan_rc = 0;
        if (json_output) {
            ScopedOutputCapture capture_stdout(std::cout, scan_report.rdbuf());
            ScopedOutputCapture capture_stderr(std::cerr, scan_report.rdbuf());
            scan_rc = enforce_release_artifact_scan(build_dir, bundles, skip_artifact_scan, sub,
                                                    &artifact_scan_status);
        } else {
            scan_rc = enforce_release_artifact_scan(build_dir, bundles, skip_artifact_scan, sub,
                                                    &artifact_scan_status);
        }
        if (json_output) {
            emit_json();
            if (scan_rc != 0)
                std::cerr << scan_report.str();
        }
        return scan_rc == 0 ? 0 : 1;
}

    // ── notarize ────────────────────────────────────────────────────────────
    //
    // Two credential flows are supported and resolved in this order:
    //
    //   1. App Store Connect API key (preferred): a `.p8` private key
    //      file plus Key ID + Issuer UUID. `xcrun notarytool` reads
    //      these via `--key/--key-id/--issuer`; rcodesign on Linux
    //      accepts the same trio via `--api-key-path`. Apple recommends
    //      this flow because the key can be rotated and scoped.
    //
    //   2. Legacy Apple-ID + Team-ID + app-specific password (typically
    //      `@keychain:AC_PASSWORD`). Kept working as a fallback so we
    //      don't break existing users mid-flight.
    //
    // Resolution precedence per credential surface (highest wins):
    //   - CLI flags (`--api-key`, `--api-key-id`, `--api-issuer`,
    //     `--apple-id`, `--team-id`, `--password`)
    //   - Environment variables (PULP_NOTARY_KEY_PATH / _ID / _ISSUER_ID,
    //     PULP_APPLE_ID, PULP_TEAM_ID)
    //   - `~/.config/pulp/secrets/notary.env` (overridable via
    //     PULP_NOTARY_ENV for tests)
    //   - `~/.pulp/config.toml` (`[signing.apple]`, legacy fields only)
    //
    // `--dry-run` short-circuits before invoking notarytool and prints
    // the resolved command line so the user (or our shell-out test) can
    // verify the flags without touching Apple's servers.
static int ship_notarize(const std::vector<std::string>& args,
                       const fs::path& root, const fs::path& build_dir) {
    const std::string sub = "notarize";
#ifndef __APPLE__
        std::cerr << "Notarization is only available on macOS.\n";
        return 1;
#else
        std::string apple_id, team_id, password;
        std::string api_key, api_key_id, api_issuer;
        std::string env_file_override;
        std::vector<std::string> explicit_paths;  // --path (repeatable)
        bool staple_only = false;
        bool dry_run = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--apple-id") {
                if (!take_ship_value(args, i, sub, args[i], apple_id)) return 2;
            } else if (args[i] == "--path") {
                std::string p;
                if (!take_ship_value(args, i, sub, args[i], p)) return 2;
                explicit_paths.push_back(p);
            } else if (args[i] == "--team-id") {
                if (!take_ship_value(args, i, sub, args[i], team_id)) return 2;
            } else if (args[i] == "--password") {
                if (!take_ship_value(args, i, sub, args[i], password)) return 2;
            } else if (args[i] == "--api-key") {
                if (!take_ship_value(args, i, sub, args[i], api_key)) return 2;
            } else if (args[i] == "--api-key-id") {
                if (!take_ship_value(args, i, sub, args[i], api_key_id)) return 2;
            } else if (args[i] == "--api-issuer") {
                if (!take_ship_value(args, i, sub, args[i], api_issuer)) return 2;
            } else if (args[i] == "--env-file") {
                if (!take_ship_value(args, i, sub, args[i], env_file_override)) return 2;
            }
            else if (args[i] == "--staple") staple_only = true;
            else if (args[i] == "--dry-run") dry_run = true;
            else return unknown_ship_arg(sub, args[i]);
        }

        // When --path is given, notarize exactly those artifacts (a
        // `.dmg`, `.pkg`, `.app`, or zipped bundle) instead of auto-
        // scanning the plugin build dirs. This is what lets `release`
        // notarize the distributable it just packaged, and what the
        // `share` one-shot points at.
        std::vector<std::string> bundles;
        if (!explicit_paths.empty()) {
            // notarytool only accepts upload containers — UDIF disk images
            // (.dmg), signed flat packages (.pkg), and .zip archives. A raw
            // .app bundle cannot be submitted directly, so reject it with a
            // pointer to `share` (which wraps it in a DMG) rather than letting
            // notarytool fail mid-submission.
            for (const auto& p : explicit_paths) {
                if (fs::path(p).extension() == ".app") {
                    std::cerr << "pulp ship notarize: notarytool cannot submit a raw"
                                 " .app bundle:\n  " << p << "\n"
                                 "  Use `pulp ship share " << p << "` (wraps it in a"
                                 " DMG, signs, notarizes, staples),\n"
                                 "  or zip it first:"
                                 " ditto -c -k --keepParent \"" << p << "\" out.zip\n";
                    return 2;
                }
            }
            bundles = explicit_paths;
        } else {
            for (auto dir_name : {"VST3", "CLAP", "AU"}) {
                auto dir = build_dir / dir_name;
                if (!fs::exists(dir)) continue;
                for (auto& entry : fs::directory_iterator(dir)) {
                    auto ext = entry.path().extension().string();
                    if (ext == ".vst3" || ext == ".clap" || ext == ".component")
                        bundles.push_back(entry.path().string());
                }
            }
        }

        if (bundles.empty() && !dry_run) {
            std::cerr << (explicit_paths.empty()
                              ? "No plugin bundles found.\n"
                              : "No --path artifacts to notarize.\n");
            return 1;
        }
        std::vector<fs::path> notarize_artifacts;
        notarize_artifacts.reserve(bundles.size());
        for (const auto& bundle : bundles)
            notarize_artifacts.emplace_back(bundle);
        // Directory-backed bundles and loose dylibs are scanned directly; a
        // zip, flat pkg or dmg is opened and its contents scanned.
        if (int rc = enforce_no_development_runtimes(notarize_artifacts); rc != 0)
            return rc;
        if (int rc = enforce_no_development_runtimes_in_containers(notarize_artifacts); rc != 0)
            return rc;

        if (staple_only) {
            int stapled = 0;
            for (auto& path : bundles) {
                std::cout << "Stapling " << fs::path(path).filename().string() << "...\n";
                if (pulp::ship::notarize_staple(path)) ++stapled;
                else std::cerr << "  FAILED\n";
            }
            std::cout << "Stapled " << stapled << "/" << bundles.size() << " bundles.\n";
            return stapled == static_cast<int>(bundles.size()) ? 0 : 1;
        }

        // ── ASC API key resolution (preferred) ──────────────────────
        // Look at the env file first so we can layer env+CLI over it.
        auto env_path = env_file_override.empty()
            ? pulp::cli::notary::default_env_path()
            : std::filesystem::path(env_file_override);
        std::string home_str;
        if (auto h = pulp::runtime::get_env("HOME")) home_str = *h;
        pulp::cli::notary::NotaryEnvFile env_file;
        bool env_file_loaded = false;
        if (!env_path.empty() && fs::exists(env_path)) {
            env_file = pulp::cli::notary::parse_env_file(env_path, home_str);
            env_file_loaded = true;
        }

        auto getenv_fn = [](const std::string& name)
            -> std::optional<std::string> {
            return pulp::runtime::get_env(name);
        };
        auto asc = pulp::cli::notary::resolve_creds(
            api_key, api_key_id, api_issuer, env_file, getenv_fn);

        // Layer legacy creds over the same surface so the failure
        // message can tell the user which lane they fell back to.
        if (apple_id.empty()) {
            if (auto e = pulp::runtime::get_env("PULP_APPLE_ID"); e && !e->empty()) apple_id = *e;
        }
        if (team_id.empty()) {
            if (auto e = pulp::runtime::get_env("PULP_TEAM_ID"); e && !e->empty()) team_id = *e;
            else if (!env_file.team_id.empty()) team_id = env_file.team_id;
        }
        if (apple_id.empty())
            apple_id = read_user_config_value("signing.apple", "apple_id");
        if (team_id.empty())
            team_id = read_user_config_value("signing.apple", "team_id");
        if (password.empty())
            password = read_user_config_value("signing.apple", "password");

        const bool use_asc = asc.complete();
        const bool use_legacy = !use_asc && !apple_id.empty() && !team_id.empty();

        if (env_file_loaded) {
            std::cout << "Loaded notary credentials from "
                      << pulp::cli::notary::redact_path(env_path.string()) << "\n";
        }
        if (use_asc) {
            std::cout << "Notary flow: App Store Connect API key (notarytool --key ...).\n"
                      << "  key      : " << pulp::cli::notary::redact_path(asc.key_path)
                      << " (from " << asc.key_path_source << ")\n"
                      << "  key-id   : " << asc.key_id
                      << " (from " << asc.key_id_source << ")\n"
                      << "  issuer   : " << asc.issuer_id
                      << " (from " << asc.issuer_id_source << ")\n";
        } else if (use_legacy) {
            if (password.empty()) password = "@keychain:AC_PASSWORD";
            std::cout << "Notary flow: legacy Apple ID + Team ID (notarytool --apple-id ...).\n"
                      << "  apple-id : " << apple_id << "\n"
                      << "  team-id  : " << team_id << "\n";
        } else {
            std::cerr << "Error: no notary credentials resolved.\n\n";
            std::cerr << "  Preferred (App Store Connect API key):\n";
            std::cerr << "    pulp ship notarize --api-key /path/AuthKey_X.p8 \\\n";
            std::cerr << "                       --api-key-id X --api-issuer <uuid>\n";
            std::cerr << "    Or store in ~/.config/pulp/secrets/notary.env:\n";
            std::cerr << "      PULP_NOTARY_KEY_PATH=\"$HOME/.config/pulp/secrets/AuthKey_X.p8\"\n";
            std::cerr << "      PULP_NOTARY_KEY_ID=\"X\"\n";
            std::cerr << "      PULP_NOTARY_ISSUER_ID=\"<uuid>\"\n\n";
            std::cerr << "  Legacy (Apple ID + app-specific password):\n";
            std::cerr << "    pulp ship notarize --apple-id you@example.com --team-id ABCDE12345\n";
            std::cerr << "    Stash password in Keychain:\n";
            std::cerr << "      security add-generic-password -s AC_PASSWORD -a you@example.com -w\n";
            return 1;
        }

        if (dry_run) {
            // Build the same notarytool argv the real path would
            // shell out, so callers (and our shell-out test) can
            // verify the resolution without involving Apple. We use
            // a placeholder bundle when no bundles are present.
            std::string sample_bundle = bundles.empty()
                ? std::string("<bundle>") : bundles.front();
            std::string cmd = "xcrun notarytool submit " + shell_quote(sample_bundle);
            if (use_asc) {
                cmd += " --key " + shell_quote(asc.key_path)
                    +  " --key-id " + shell_quote(asc.key_id)
                    +  " --issuer " + shell_quote(asc.issuer_id);
            } else {
                cmd += " --apple-id " + shell_quote(apple_id)
                    +  " --team-id " + shell_quote(team_id)
                    +  " --password " + shell_quote(password);
            }
            cmd += " --wait";
            std::cout << "(--dry-run) would invoke:\n  " << cmd << "\n";
            return 0;
        }

        int success_count = 0;
        for (auto& path : bundles) {
            auto name = fs::path(path).filename().string();
            std::cout << "Submitting " << name << " for notarization...\n";
            auto uuid = use_asc
                ? pulp::ship::notarize_submit_asc(path, asc.key_path,
                                                  asc.key_id, asc.issuer_id)
                : pulp::ship::notarize_submit(path, apple_id, team_id, password);
            if (!uuid) { std::cerr << "  Submission FAILED\n"; continue; }
            std::cout << "  Request UUID: " << *uuid << "\n";
            auto status = use_asc
                ? pulp::ship::notarize_check_asc(*uuid, asc.key_path,
                                                 asc.key_id, asc.issuer_id)
                : pulp::ship::notarize_check(*uuid, apple_id, team_id, password);
            if (status.success) {
                std::cout << "  Notarization succeeded. Stapling...\n";
                if (pulp::ship::notarize_staple(path)) std::cout << "  Stapled " << name << "\n";
                else std::cerr << "  Staple FAILED\n";
                ++success_count;
            } else {
                std::cerr << "  Notarization FAILED: " << status.message << "\n";
            }
        }
        std::cout << "Notarized " << success_count << "/" << bundles.size() << " bundles.\n";
        return success_count == static_cast<int>(bundles.size()) ? 0 : 1;
#endif
}

    // ── release (sign → package → notarize → staple, one command) ──────────
    //
    // Item 7.4 (macos-plugin-authoring-plan): one-command pipeline that
    // walks the entire macOS distribution surface for a Pulp plugin.
    // Equivalent to (under the hood):
    //
    //   pulp ship sign     --identity "..."
    //   pulp ship package  --version "..."  [--pkg | --dmg]
    //   pulp ship notarize --apple-id ... --team-id ...    (macos only)
    //   pulp ship notarize --staple                        (final step)
    //
    // Each stage short-circuits on failure so a broken sign doesn't try
    // to notarize garbage. Stages are skippable so CI lanes that only
    // care about, say, the package step can `--skip-sign --skip-notarize`.
    //
    // Notarization requires real Apple credentials — when `--skip-notarize`
    // is passed (or when neither `--apple-id`/`--team-id` nor
    // `signing.apple.*` config is set), the pipeline runs sign+package
    // only and exits cleanly so CI can still exercise the orchestration
    // without notarytool round-trips.
static int ship_release(const std::vector<std::string>& args,
                       const fs::path& root, const fs::path& build_dir) {
    const std::string sub = "release";
        std::string target = "macos";
        std::string identity, apple_id, team_id, password, version;
        std::string api_key, api_key_id, api_issuer, installer_identity, entitlements;
        bool want_pkg = false, want_dmg = false;
        bool skip_sign = false, skip_package = false, skip_notarize = false;
        bool ship_inspector = false, ship_inspector_runtime_eval = false;

        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--target") {
                if (!take_ship_value(args, i, sub, args[i], target)) return 2;
            } else if (args[i] == "--identity") {
                if (!take_ship_value(args, i, sub, args[i], identity)) return 2;
            } else if (args[i] == "--installer-identity") {
                if (!take_ship_value(args, i, sub, args[i], installer_identity)) return 2;
            } else if (args[i] == "--entitlements") {
                if (!take_ship_value(args, i, sub, args[i], entitlements))
                    return 2;
            } else if (args[i] == "--apple-id") {
                if (!take_ship_value(args, i, sub, args[i], apple_id)) return 2;
            } else if (args[i] == "--team-id") {
                if (!take_ship_value(args, i, sub, args[i], team_id)) return 2;
            } else if (args[i] == "--password") {
                if (!take_ship_value(args, i, sub, args[i], password)) return 2;
            } else if (args[i] == "--api-key") {
                if (!take_ship_value(args, i, sub, args[i], api_key)) return 2;
            } else if (args[i] == "--api-key-id") {
                if (!take_ship_value(args, i, sub, args[i], api_key_id)) return 2;
            } else if (args[i] == "--api-issuer") {
                if (!take_ship_value(args, i, sub, args[i], api_issuer)) return 2;
            } else if (args[i] == "--version") {
                if (!take_ship_value(args, i, sub, args[i], version)) return 2;
            } else if (args[i] == "--pkg") {
                want_pkg = true;
            } else if (args[i] == "--dmg") {
                want_dmg = true;
            } else if (args[i] == "--ship-inspector") {
                ship_inspector = true;
            } else if (args[i] == "--ship-inspector-runtime-eval") {
                ship_inspector_runtime_eval = true;
            } else if (args[i] == "--skip-sign") {
                skip_sign = true;
            } else if (args[i] == "--skip-package") {
                skip_package = true;
            } else if (args[i] == "--skip-notarize") {
                skip_notarize = true;
            } else {
                return unknown_ship_arg(sub, args[i]);
            }
        }

        if (target != "macos") {
            std::cerr << "pulp ship release: --target " << target
                      << " is not implemented yet (only macos).\n";
            return 1;
        }
        if (want_pkg && want_dmg) {
            std::cerr << "pulp ship release: --pkg and --dmg are mutually "
                         "exclusive (item 7.5 picks one per artifact).\n";
            return 2;
        }

#ifndef __APPLE__
        std::cerr << "pulp ship release: macOS-only (notarization + .pkg/.dmg).\n";
        return 1;
#else
        // Stage 1: sign. Skippable for CI dry-runs.
        if (!skip_sign) {
            std::cout << "── Stage 1/4: sign ────────────────────────────────\n";
            std::vector<std::string> sign_args = {"sign"};
            if (!identity.empty()) {
                sign_args.push_back("--identity");
                sign_args.push_back(identity);
            }
            if (!entitlements.empty()) {
                sign_args.push_back("--entitlements");
                sign_args.push_back(entitlements);
            }
            int sign_rc = cmd_ship(sign_args);
            if (sign_rc != 0) {
                std::cerr << "pulp ship release: sign stage failed; aborting "
                             "before package/notarize.\n";
                return sign_rc;
            }
            // The bundle pass above only walks VST3/CLAP/AU. Standalone
            // `.app` bundles (which the package stage wraps into a DMG) must
            // be signed too, or notarizing the resulting disk image fails on
            // an unsigned app. Sign each one explicitly via `sign --path`.
            auto standalone = build_dir / "Standalone";
            if (fs::exists(standalone)) {
                for (auto& e : fs::directory_iterator(standalone)) {
                    if (e.path().extension() != ".app") continue;
                    std::vector<std::string> app_args =
                        {"sign", "--path", e.path().string()};
                    if (!identity.empty()) {
                        app_args.push_back("--identity");
                        app_args.push_back(identity);
                    }
                    if (cmd_ship(app_args) != 0) {
                        std::cerr << "pulp ship release: failed to sign standalone app "
                                  << e.path().filename().string() << "\n";
                        return 1;
                    }
                }
            }
        } else {
            std::cout << "── Stage 1/4: sign (SKIPPED) ──────────────────────\n";
        }

        // Stage 2: package. The pkg vs dmg decision lives in cmd_ship
        // 'package' itself.
        //
        // We notarize the *distributable* (the `.dmg`/`.pkg` this stage
        // produces), not the loose plugin bundles — otherwise `release
        // --dmg` would emit a signed-but-unnotarized disk image and the
        // command name would be a lie (Gatekeeper rejects it with
        // "Unnotarized Developer ID"). Stamp the time before packaging so
        // we can tell freshly-built artifacts from stale ones left in
        // artifacts/ by an earlier run.
        std::vector<std::string> release_artifacts;
        auto pkg_t0 = fs::file_time_type::clock::now();
        if (!skip_package) {
            std::cout << "── Stage 2/4: package ─────────────────────────────\n";
            std::vector<std::string> pkg_args = {"package"};
            if (!version.empty()) {
                pkg_args.push_back("--version");
                pkg_args.push_back(version);
            }
            if (want_pkg) pkg_args.push_back("--pkg");
            if (want_dmg) pkg_args.push_back("--dmg");
            if (ship_inspector) pkg_args.push_back("--ship-inspector");
            if (ship_inspector_runtime_eval)
                pkg_args.push_back("--ship-inspector-runtime-eval");
            // Plumb the Developer ID Installer identity so `package` signs the
            // flat package it builds — an unsigned .pkg cannot be notarized.
            if (!installer_identity.empty()) {
                pkg_args.push_back("--installer-identity");
                pkg_args.push_back(installer_identity);
            }
            // The Application identity re-signs each stripped plug-in copy.
            if (!identity.empty()) {
                pkg_args.push_back("--identity");
                pkg_args.push_back(identity);
            }
            if (!entitlements.empty()) {
                pkg_args.push_back("--entitlements");
                pkg_args.push_back(entitlements);
            }
            int pkg_rc = cmd_ship(pkg_args);
            if (pkg_rc != 0) {
                std::cerr << "pulp ship release: package stage failed; "
                             "aborting before notarize.\n";
                return pkg_rc;
            }
            auto artifacts = root / "artifacts";
            if (fs::exists(artifacts)) {
                for (auto& entry : fs::directory_iterator(artifacts)) {
                    auto ext = entry.path().extension().string();
                    if (ext != ".dmg" && ext != ".pkg") continue;
                    std::error_code ec;
                    auto mtime = fs::last_write_time(entry.path(), ec);
                    if (!ec && mtime >= pkg_t0)
                        release_artifacts.push_back(entry.path().string());
                }
            }
            // `package` builds the DMG but does not sign the disk image
            // itself. Sign each freshly-built .dmg (unless signing was
            // skipped) so it passes the signature guard below and Gatekeeper
            // accepts the downloaded image.
            if (!skip_sign) {
                for (auto& a : release_artifacts) {
                    if (fs::path(a).extension() != ".dmg") continue;
                    std::vector<std::string> dmg_args = {"sign", "--path", a};
                    if (!identity.empty()) {
                        dmg_args.push_back("--identity");
                        dmg_args.push_back(identity);
                    }
                    if (cmd_ship(dmg_args) != 0)
                        std::cerr << "pulp ship release: warning — failed to sign "
                                  << fs::path(a).filename().string() << "\n";
                }
            }
        } else {
            std::cout << "── Stage 2/4: package (SKIPPED) ───────────────────\n";
        }

        // Stage 3 + 4: notarize + staple. Submission requires Apple
        // credentials — when they aren't available we run the
        // orchestration up to here and exit cleanly. CI can pass
        // `--skip-notarize` explicitly to make that decision visible.
        if (skip_notarize) {
            std::cout << "── Stage 3/4: notarize (SKIPPED) ──────────────────\n";
            std::cout << "── Stage 4/4: staple   (SKIPPED) ──────────────────\n";
            std::cout << "\npulp ship release: sign+package complete; "
                         "notarization skipped by request.\n";
            return 0;
        }

        // Defer credential resolution to the notarize handler — it
        // already has the apple_id/team_id/password CLI→env→config
        // fallback chain and the helpful "where to find these" hint.
        std::cout << "── Stage 3/4: notarize ────────────────────────────\n";
        std::vector<std::string> nz_args = {"notarize"};
        if (!api_key.empty())     { nz_args.push_back("--api-key");     nz_args.push_back(api_key); }
        if (!api_key_id.empty())  { nz_args.push_back("--api-key-id");  nz_args.push_back(api_key_id); }
        if (!api_issuer.empty())  { nz_args.push_back("--api-issuer");  nz_args.push_back(api_issuer); }
        if (!apple_id.empty()) { nz_args.push_back("--apple-id"); nz_args.push_back(apple_id); }
        if (!team_id.empty())  { nz_args.push_back("--team-id");  nz_args.push_back(team_id); }
        if (!password.empty()) { nz_args.push_back("--password"); nz_args.push_back(password); }
        // Only submit artifacts that are actually signed. notarytool rejects
        // an unsigned .pkg/.dmg, and an unsigned installer would never pass
        // Gatekeeper, so verify each and skip (loudly) the unsigned ones
        // instead of submitting garbage. `.pkg` needs a Developer ID
        // Installer signature; `.dmg` a Developer ID Application one.
        std::vector<std::string> signed_artifacts;
        for (auto& a : release_artifacts) {
            auto ext = fs::path(a).extension().string();
            std::string verify = (ext == ".pkg")
                ? "pkgutil --check-signature " + shell_quote(a) + " >/dev/null 2>&1"
                : "codesign --verify " + shell_quote(a) + " >/dev/null 2>&1";
            if (run(verify) == 0) {
                signed_artifacts.push_back(a);
            } else {
                std::cerr << "  skipping unsigned artifact "
                          << fs::path(a).filename().string()
                          << (ext == ".pkg"
                                  ? " — pass --installer-identity \"Developer ID Installer: ...\"\n"
                                  : " — needs a Developer ID Application signature\n");
            }
        }
        // When packaging produced artifacts but none are signed, refuse to
        // fall through to the bundle scan (that would notarize loose bundles
        // the user didn't ask to distribute). Only the genuine
        // `--skip-package` plugin flow keeps the bundle-scan fallback.
        if (!release_artifacts.empty() && signed_artifacts.empty()) {
            std::cerr << "pulp ship release: no signed distributable to notarize"
                         " — configure the signing identities and re-run.\n";
            return 1;
        }
        for (auto& a : signed_artifacts) {
            nz_args.push_back("--path");
            nz_args.push_back(a);
            std::cout << "  artifact: " << fs::path(a).filename().string() << "\n";
        }
        int nz_rc = cmd_ship(nz_args);
        if (nz_rc != 0) {
            std::cerr << "pulp ship release: notarize stage failed.\n";
            return nz_rc;
        }

        // The notarize handler already staples on success, so the
        // Stage 4 line is a status echo, not a re-run.
        std::cout << "── Stage 4/4: staple (handled by notarize stage) ──\n";
        std::cout << "\npulp ship release: macOS pipeline complete.\n";
        return 0;
#endif
}

    // ── auv3-xcodeproj (one-click Xcode flow) ───────────────────────────────
    //
    // Thin wrapper around `cmake -G Xcode` that generates a separate Xcode
    // build tree ready to build the requested `<target>_AUv3` target for an
    // iOS Simulator, connected iOS device, or macOS. Picks the right SDK +
    // the right entitlements template from
    // `tools/templates/auv3/iOS-{Simulator,Device}-Entitlements.plist.template`.
    //
    // Usage:
    //   pulp ship auv3-xcodeproj <target>           # iphonesimulator (default)
    //   pulp ship auv3-xcodeproj <target> --sdk iphoneos
    //   pulp ship auv3-xcodeproj <target> --sdk macosx
    //   pulp ship auv3-xcodeproj <target> --output build-ios/MyPlugin.xcodeproj
    //   pulp ship auv3-xcodeproj <target> --open    # open in Xcode after gen
    //
    // The wrapper intentionally writes to a separate build dir (default
    // `build/xcode/<target>-<sdk>`) so it does not collide with the user's
    // normal `build/` Ninja/Makefile cache. The full Xcode-project
    // generation requires Xcode and the matching iOS SDK to be installed.
    // `--dry-run` still exits 0 before those checks so CI / sandboxed
    // environments can exercise the wrapper without a real Xcode install.
static int ship_auv3_xcodeproj(const std::vector<std::string>& args,
                       const fs::path& root, const fs::path& build_dir) {
    const std::string sub = "auv3-xcodeproj";
#ifndef __APPLE__
        std::cerr << "pulp ship auv3-xcodeproj: macOS-only (requires Xcode + iOS SDKs).\n";
        return 1;
#else
        std::string target_name, sdk = "iphonesimulator", output_dir;
        bool open_after = false;
        bool dry_run = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--sdk") {
                if (!take_ship_value(args, i, sub, args[i], sdk)) return 2;
            } else if (args[i] == "--output") {
                if (!take_ship_value(args, i, sub, args[i], output_dir)) return 2;
            } else if (args[i] == "--open") {
                open_after = true;
            } else if (args[i] == "--dry-run") {
                // Print the cmake invocation that would run but do not
                // actually shell out. Lets the shell-out test exercise
                // the argument-parsing + SDK-selection logic without
                // requiring Xcode in CI.
                dry_run = true;
            } else if (!args[i].empty() && args[i][0] != '-' && target_name.empty()) {
                target_name = args[i];
            } else {
                return unknown_ship_arg(sub, args[i]);
            }
        }

        if (target_name.empty()) {
            std::cerr <<
                "Usage: pulp ship auv3-xcodeproj <target> "
                "[--sdk iphonesimulator|iphoneos|macosx] "
                "[--output <dir>] [--open] [--dry-run]\n"
                "Generates an Xcode project for an AUv3 target ready to "
                "build for the iOS Simulator, a connected device, or macOS.\n";
            return 2;
        }

        const bool sdk_ok =
            (sdk == "iphonesimulator" || sdk == "iphoneos" || sdk == "macosx");
        if (!sdk_ok) {
            std::cerr << "pulp ship auv3-xcodeproj: unknown --sdk value '" << sdk
                      << "'. Expected one of: iphonesimulator, iphoneos, macosx.\n";
            return 2;
        }

        if (output_dir.empty()) {
            output_dir = (root / "build" / "xcode" /
                          (target_name + "-" + sdk)).string();
        }
        fs::create_directories(output_dir);

        // Resolve the iOS toolchain only for iOS SDKs; macosx uses the
        // default native compiler and CMake's bundled Xcode generator
        // without an extra toolchain file.
        std::string toolchain;
        std::string ios_platform_arg;
        if (sdk == "iphonesimulator") {
            toolchain = (root / "tools" / "cmake" / "ios.toolchain.cmake").string();
            ios_platform_arg = "SIMULATOR64";
        } else if (sdk == "iphoneos") {
            toolchain = (root / "tools" / "cmake" / "ios.toolchain.cmake").string();
            ios_platform_arg = "OS";
        }

        std::string configure_cmd =
            "cmake -S " + shell_quote(root.string()) +
            " -B " + shell_quote(output_dir) +
            " -G Xcode";
        if (!toolchain.empty()) {
            // Only require the toolchain on disk when we're actually
            // going to invoke cmake. `--dry-run` is allowed to print
            // the resolved invocation against a fake project that
            // doesn't carry tools/cmake/ios.toolchain.cmake (e.g. the
            // shell-out tests). Real runs still hard-fail below.
            if (!dry_run && !fs::exists(toolchain)) {
                std::cerr << "pulp ship auv3-xcodeproj: iOS toolchain not "
                             "found at " << toolchain << "\n";
                return 1;
            }
            configure_cmd += " -DCMAKE_TOOLCHAIN_FILE=" + shell_quote(toolchain);
            configure_cmd += " -DIOS_PLATFORM=" + ios_platform_arg;
        } else {
            // macosx: explicit sysroot so users on machines with both
            // SDKs installed get a deterministic result.
            configure_cmd += " -DCMAKE_OSX_SYSROOT=macosx";
        }

        std::cout << "pulp ship auv3-xcodeproj: generating Xcode project\n"
                  << "  target = " << target_name << "\n"
                  << "  sdk    = " << sdk << "\n"
                  << "  output = " << output_dir << "\n";

        // Configure is target-agnostic: CMake generates the project, and the
        // build hint selects the conventional AUv3 target that CMake creates.
        // Keep the follow-up build under the same host lease, QoS, watchdog,
        // and build-directory lock as every other Pulp build. The absolute
        // path keeps the hint usable when the caller's cwd is outside root.
        const auto governed_build = root / "tools" / "ci" / "governed-build.sh";
        const std::string build_hint = shell_quote(governed_build.string()) + " cmake --build " +
                                       shell_quote(output_dir) + " --target " +
                                       shell_quote(target_name + "_AUv3");

        if (dry_run) {
            std::cout << "  cmake  = " << configure_cmd << "\n";
            std::cout << "  build  = " << build_hint << "\n";
            std::cout << "(--dry-run: no cmake invocation)\n";
            return 0;
        }

        // Refuse to invoke cmake when the developer-tools shim is the
        // bare `/usr/bin/xcrun`-pointing stub that ships with macOS but
        // has no full Xcode behind it. Generating an Xcode project with
        // only the command-line tools succeeds in part but produces a
        // .xcodeproj that the actual Xcode.app refuses to open.
        //
        // Accept any full-Xcode developer path of the form
        // `<...>/Xcode*.app/Contents/Developer`. We must NOT hard-match
        // the literal substring `Xcode.app` because beta-channel users
        // run `Xcode-beta.app`, `Xcode_15.app`, etc., and the previous
        // check blocked all of them. We still reject the command-line-tools-only
        // selection (`/Library/Developer/CommandLineTools`) by requiring both
        // `.app/` AND `/Contents/Developer` in the path.
        std::string xcselect = exec_output("xcode-select -p 2>/dev/null");
        // trim trailing newline
        while (!xcselect.empty() &&
               (xcselect.back() == '\n' || xcselect.back() == '\r'))
            xcselect.pop_back();
        if (xcselect.empty() ||
            !pulp::cli::looks_like_full_xcode_developer_dir(xcselect)) {
            std::cerr << "pulp ship auv3-xcodeproj: full Xcode.app not "
                         "selected (xcode-select -p reports '" << xcselect
                      << "').\n"
                         "Run `sudo xcode-select -s /Applications/Xcode.app/"
                         "Contents/Developer` (or `Xcode-beta.app/Contents/"
                         "Developer`) and retry, or pass --dry-run.\n";
            return 1;
        }

        int rc = run_with_spinner(configure_cmd, "Generating Xcode project");
        if (rc != 0) {
            std::cerr << "pulp ship auv3-xcodeproj: cmake generation failed "
                         "(exit " << rc << ").\n";
            return rc;
        }

        // Resolve the generated .xcodeproj for the open hint + the optional
        // `--open` shortcut. CMake names it <project>.xcodeproj based on
        // the top-level `project()` call, so we glob for the first one we
        // find in the build dir.
        fs::path xcodeproj;
        for (auto& entry : fs::directory_iterator(output_dir)) {
            if (entry.path().extension() == ".xcodeproj") {
                xcodeproj = entry.path();
                break;
            }
        }
        if (xcodeproj.empty()) {
            std::cerr << "pulp ship auv3-xcodeproj: no .xcodeproj produced "
                         "in " << output_dir << ". Check the cmake log.\n";
            return 1;
        }

        std::cout << "\nXcode project: " << xcodeproj.string() << "\n";
        std::cout << "  open in Xcode: open " << shell_quote(xcodeproj.string()) << "\n";
        std::cout << "  build from CLI: " << build_hint << "\n";

        if (open_after) {
            std::string open_cmd = "open " + shell_quote(xcodeproj.string());
            int orc = run(open_cmd);
            if (orc != 0) {
                std::cerr << "pulp ship auv3-xcodeproj: `open` returned "
                          << orc << ".\n";
                return orc;
            }
        }
        return 0;
#endif
}

    // ── appcast ─────────────────────────────────────────────────────────────
static int ship_appcast(const std::vector<std::string>& args,
                       const fs::path& root, const fs::path& build_dir) {
    const std::string sub = "appcast";
        std::string version, notes, url, download_url, output_path, title, sign_key, min_os;
        std::string sign_key_file, build_number, notes_html_file, release_notes_url;
        std::string full_release_notes_url, channel, installation_type = "auto", pub_date;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--version") {
                if (!take_ship_value(args, i, sub, args[i], version)) return 2;
            } else if (args[i] == "--notes") {
                if (!take_ship_value(args, i, sub, args[i], notes)) return 2;
            } else if (args[i] == "--url") {
                if (!take_ship_value(args, i, sub, args[i], url)) return 2;
            } else if (args[i] == "--download-url") {
                if (!take_ship_value(args, i, sub, args[i], download_url)) return 2;
            } else if (args[i] == "--output") {
                if (!take_ship_value(args, i, sub, args[i], output_path)) return 2;
            } else if (args[i] == "--title") {
                if (!take_ship_value(args, i, sub, args[i], title)) return 2;
            } else if (args[i] == "--sign-key") {
                if (!take_ship_value(args, i, sub, args[i], sign_key)) return 2;
            } else if (args[i] == "--min-os") {
                if (!take_ship_value(args, i, sub, args[i], min_os)) return 2;
            } else if (args[i] == "--sign-key-file") {
                if (!take_ship_value(args, i, sub, args[i], sign_key_file)) return 2;
            } else if (args[i] == "--build-number") {
                if (!take_ship_value(args, i, sub, args[i], build_number)) return 2;
            } else if (args[i] == "--notes-html-file") {
                if (!take_ship_value(args, i, sub, args[i], notes_html_file)) return 2;
            } else if (args[i] == "--release-notes-url") {
                if (!take_ship_value(args, i, sub, args[i], release_notes_url)) return 2;
            } else if (args[i] == "--full-release-notes-url") {
                if (!take_ship_value(args, i, sub, args[i], full_release_notes_url)) return 2;
            } else if (args[i] == "--channel") {
                if (!take_ship_value(args, i, sub, args[i], channel)) return 2;
            } else if (args[i] == "--installation-type") {
                if (!take_ship_value(args, i, sub, args[i], installation_type)) return 2;
            } else if (args[i] == "--pub-date") {
                if (!take_ship_value(args, i, sub, args[i], pub_date)) return 2;
            } else {
                return unknown_ship_arg(sub, args[i]);
            }
        }

        if (!sign_key.empty() && !sign_key_file.empty()) {
            std::cerr << "Error: pass --sign-key or --sign-key-file, not both.\n";
            return 2;
        }
        if (!notes.empty() && !notes_html_file.empty()) {
            std::cerr << "Error: pass --notes or --notes-html-file, not both.\n";
            return 2;
        }
        if (installation_type != "auto" && installation_type != "package" &&
            installation_type != "none") {
            std::cerr << "Error: --installation-type must be auto, package or none.\n";
            return 2;
        }
        if (!sign_key_file.empty()) {
            // The key file is Sparkle's `generate_keys -x` format: one line of
            // base64. Read it here so the secret never appears in argv / ps.
            std::ifstream key_in(sign_key_file);
            if (!key_in) {
                std::cerr << "Error: cannot read --sign-key-file " << sign_key_file << "\n";
                return 1;
            }
            std::string key((std::istreambuf_iterator<char>(key_in)),
                            std::istreambuf_iterator<char>());
            key.erase(std::remove_if(key.begin(), key.end(),
                                     [](unsigned char c) { return std::isspace(c); }),
                      key.end());
            if (key.empty()) {
                std::cerr << "Error: --sign-key-file " << sign_key_file << " is empty\n";
                return 1;
            }
            sign_key = std::move(key);
        }
        std::string notes_html;
        if (!notes_html_file.empty()) {
            std::ifstream notes_in(notes_html_file);
            if (!notes_in) {
                std::cerr << "Error: cannot read --notes-html-file " << notes_html_file << "\n";
                return 1;
            }
            notes_html.assign(std::istreambuf_iterator<char>(notes_in),
                              std::istreambuf_iterator<char>());
            if (notes_html.find("]]>") != std::string::npos) {
                // The notes are written into a CDATA section, which "]]>" ends.
                std::cerr << "Error: --notes-html-file contains \"]]>\", which would "
                             "terminate the appcast's CDATA section.\n";
                return 1;
            }
        }

        if (version.empty()) version = "0.1.0";
        if (url.empty()) {
            std::cerr << "Usage: pulp ship appcast --url <artifact-or-url> "
                         "[--download-url https://example.com/Plugin-1.0.pkg] "
                         "--version 1.0.0\n";
            return 1;
        }
        if (output_path.empty()) output_path = (root / "artifacts" / "appcast.xml").string();

        // Load existing appcast to append
        pulp::ship::Appcast feed;
        {
            std::ifstream existing(output_path);
            if (existing.good()) {
                std::string xml((std::istreambuf_iterator<char>(existing)),
                                std::istreambuf_iterator<char>());
                if (auto parsed = pulp::ship::Appcast::from_xml(xml)) feed = std::move(*parsed);
            }
        }

        if (title.empty() && feed.title.empty()) title = "Plugin Updates";
        if (!title.empty()) feed.title = title;

        pulp::ship::AppcastItem item;
        item.version = version;
        item.title = "Version " + version;
        item.build_number = build_number;
        item.description = !notes_html.empty() ? notes_html
                         : notes.empty()       ? ""
                                               : "<p>" + notes + "</p>";
        item.download_url = download_url.empty() ? url : download_url;
        if (!min_os.empty()) item.minimum_os = min_os;
        item.channel = channel;
        item.release_notes_link = release_notes_url;
        item.full_release_notes_link = full_release_notes_url;
        // Sparkle 2 needs sparkle:installationType="package" to run a .pkg
        // through /usr/sbin/installer; without it a package download is
        // treated as an archive and the update fails after the download.
        if (installation_type == "package")
            item.installation_type = "package";
        else if (installation_type == "auto")
            item.installation_type = pulp::ship::sparkle_installation_type_for(
                item.download_url);

        auto url_as_path = fs::path(url);
        if (fs::exists(url_as_path)) {
            item.file_size = fs::file_size(url_as_path);
            if (!sign_key.empty()) {
                // Hard-fail on missing/failed signing. Writing
                // an empty edSignature into the appcast looked like a
                // successful sign but produced unsigned XML that Sparkle
                // rejects silently — worse than no signing at all.
                // Ed25519 is wired through pulp::runtime::ed25519_sign.
                auto sig = pulp::ship::sign_file_ed25519(url_as_path.string(), sign_key);
                if (!sig || sig->empty()) {
                    std::cerr << "Error: --sign-key Ed25519 signing failed. Refusing "
                                 "to emit an empty signature into the appcast.\n";
                    std::cerr << "  Check that the key is a base64-encoded 32-byte "
                                 "seed or 64-byte NaCl secret key,\n";
                    std::cerr << "  and that the artifact at " << url_as_path
                              << " is readable.\n";
                    return 1;
                }
                item.ed_signature = std::move(*sig);
            }
        } else if (!sign_key.empty()) {
            std::cerr << "Error: --sign-key requires a local file path to compute the signature.\n";
            std::cerr << "  The remote URL cannot be signed. Download the file first, then pass\n";
            std::cerr << "  the local path as --url and set --download-url to the public enclosure URL.\n";
            return 1;
        }

        if (!pub_date.empty()) {
            item.pub_date = pub_date;
        } else {
            auto now = std::time(nullptr); char buf[64];
            std::strftime(buf, sizeof(buf), "%a, %d %b %Y %H:%M:%S %z", std::localtime(&now));
            item.pub_date = buf;
        }

        // Re-running for the same version replaces that entry rather than
        // listing it twice, and a feed never gains an entry older than one it
        // already offers: Sparkle compares sparkle:version (the build number),
        // so a lower one would be silently ignored by every client that
        // already has the newer build.
        const auto effective_build = [](const pulp::ship::AppcastItem& it) {
            return it.build_number.empty() ? it.version : it.build_number;
        };
        feed.items.erase(
            std::remove_if(feed.items.begin(), feed.items.end(),
                           [&](const pulp::ship::AppcastItem& existing) {
                               return existing.channel == item.channel &&
                                      existing.version == item.version;
                           }),
            feed.items.end());
        for (const auto& existing : feed.items) {
            if (existing.channel != item.channel) continue;
            if (pulp::ship::compare_versions(effective_build(item),
                                             effective_build(existing)) <= 0) {
                std::cerr << "Error: build " << effective_build(item)
                          << " is not newer than build " << effective_build(existing)
                          << " (version " << existing.version
                          << ") already in " << output_path << ".\n";
                std::cerr << "  Sparkle orders updates by sparkle:version; raise --build-number.\n";
                return 1;
            }
        }
        feed.items.insert(feed.items.begin(), std::move(item));
        const auto parent = fs::path(output_path).parent_path();
        if (!parent.empty()) fs::create_directories(parent);
        std::ofstream out(output_path);
        if (!out) { std::cerr << "Error: cannot write to " << output_path << "\n"; return 1; }
        out << feed.to_xml();
        std::cout << "Appcast written to " << output_path << " (" << feed.items.size() << " items)\n";
        return 0;
}

    // ── share ─────────────────────────────────────────────────────────────
    //
    // Opinionated one-shot for the "I built something cool and want to hand
    // it to a friend / put it on a TestFlight-style page" case — point it at
    // a standalone `.app`, a `.dmg`, or a `.pkg` and it produces a signed,
    // notarized, stapled, Gatekeeper-accepted distributable without the full
    // repo release pipeline. Built on the `sign --path` / `notarize --path`
    // primitives:
    //
    //   .app  → codesign (hardened runtime) → wrap in DMG → codesign DMG →
    //           notarize+staple DMG → spctl verify
    //   .dmg  → codesign DMG → notarize+staple → spctl verify
    //   .pkg  → notarize+staple (already productsigned) → spctl verify
    //
    // The final `spctl` is the exact check a downloader's Gatekeeper runs, so
    // a green result here means the friend will not see "Unnotarized
    // Developer ID". `--dry-run` prints the plan without touching anything.
static int ship_share(const std::vector<std::string>& args,
                       const fs::path& root, const fs::path& build_dir) {
    const std::string sub = "share";
#ifndef __APPLE__
        std::cerr << "pulp ship share: macOS-only (codesign + notarization + DMG).\n";
        return 1;
#else
        std::string input, identity, version, output_dir, entitlements;
        std::string api_key, api_key_id, api_issuer, apple_id, team_id, password;
        bool dry_run = false;
        bool ship_inspector = false, ship_inspector_runtime_eval = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--identity") {
                if (!take_ship_value(args, i, sub, args[i], identity)) return 2;
            } else if (args[i] == "--version") {
                if (!take_ship_value(args, i, sub, args[i], version)) return 2;
            } else if (args[i] == "--output") {
                if (!take_ship_value(args, i, sub, args[i], output_dir)) return 2;
            } else if (args[i] == "--entitlements") {
                if (!take_ship_value(args, i, sub, args[i], entitlements)) return 2;
            } else if (args[i] == "--api-key") {
                if (!take_ship_value(args, i, sub, args[i], api_key)) return 2;
            } else if (args[i] == "--api-key-id") {
                if (!take_ship_value(args, i, sub, args[i], api_key_id)) return 2;
            } else if (args[i] == "--api-issuer") {
                if (!take_ship_value(args, i, sub, args[i], api_issuer)) return 2;
            } else if (args[i] == "--apple-id") {
                if (!take_ship_value(args, i, sub, args[i], apple_id)) return 2;
            } else if (args[i] == "--team-id") {
                if (!take_ship_value(args, i, sub, args[i], team_id)) return 2;
            } else if (args[i] == "--password") {
                if (!take_ship_value(args, i, sub, args[i], password)) return 2;
            } else if (args[i] == "--dry-run") {
                dry_run = true;
            } else if (args[i] == "--ship-inspector") {
                ship_inspector = true;
            } else if (args[i] == "--ship-inspector-runtime-eval") {
                ship_inspector_runtime_eval = true;
            } else if (!args[i].empty() && args[i][0] != '-' && input.empty()) {
                input = args[i];
            } else {
                return unknown_ship_arg(sub, args[i]);
            }
        }

        if (input.empty()) {
            std::cerr <<
                "Usage: pulp ship share <app-or-dmg-or-pkg> [--identity \"...\"]\n"
                "                       [--version X.Y.Z] [--output <dir>]\n"
                "                       [--entitlements <plist>] [notarization creds]\n"
                "                       [--ship-inspector]\n"
                "                       [--ship-inspector-runtime-eval]\n"
                "                       [--dry-run]\n"
                "Signs, notarizes, staples, and Gatekeeper-verifies a single\n"
                "artifact for sharing. .app inputs are wrapped in a DMG first.\n";
            return 2;
        }
        if (!fs::exists(input)) {
            std::cerr << "pulp ship share: not found: " << input << "\n";
            return 1;
        }
        auto ext = fs::path(input).extension().string();
        if (ext != ".app" && ext != ".dmg" && ext != ".pkg") {
            std::cerr << "pulp ship share: unsupported input '" << ext
                      << "' — expected .app, .dmg, or .pkg.\n";
            return 2;
        }
        if (int rc = enforce_no_development_runtimes({fs::path(input)}); rc != 0)
            return rc;
        if (int rc = enforce_no_development_runtimes_in_containers({fs::path(input)}); rc != 0)
            return rc;
        auto inspector_report =
            pulp::cli::inspector_shipping::empty_report();
        if (ext == ".app") {
            const auto executable =
                pulp::cli::mac_runtime::resolve_standalone_executable(
                    input, pulp::cli::mac_runtime::make_default_env());
            if (executable.empty()) {
                std::cerr << "pulp ship share: could not resolve CFBundleExecutable "
                             "for inspector evidence scan: " << input << "\n";
                return 2;
            }
            inspector_report =
                pulp::cli::inspector_shipping::load_exact_artifact_report(
                    executable, executable.parent_path());
            if (!inspector_report.complete) {
                std::cerr << "pulp ship share: " << inspector_report.error << "\n";
                return 2;
            }
        } else if (!dry_run) {
            std::string inspection_error;
            if (!pulp::cli::inspector_shipping::load_container_artifact_report(
                    input, inspector_report, inspection_error)) {
                std::cerr << "pulp ship share: " << inspection_error << "\n";
                return 2;
            }
        }
        if ((ext == ".app" || !dry_run) &&
            !inspector_acknowledgements_match(
                inspector_report, ship_inspector,
                ship_inspector_runtime_eval, "pulp ship share")) {
            return 2;
        }

        if (version.empty()) version = read_project_cmake_version(root);
        if (version.empty()) version = PULP_SDK_VERSION;
        identity = ship_config(identity, "PULP_SIGN_IDENTITY",
                               "signing.apple", "identity");
        if (entitlements.empty()) {
            auto def = default_entitlements(root);
            if (fs::exists(def)) entitlements = def.string();
        }
        if (ext == ".app") {
            if (int rc =
                    enforce_jit_entitlement(build_dir, fs::path(entitlements), {fs::path(input)});
                rc != 0)
                return rc;
        }

        auto artifacts = output_dir.empty() ? (root / "artifacts")
                                            : fs::path(output_dir);
        auto stem = fs::path(input).stem().string();
        auto dmg_target = (artifacts / (stem + "-" + version + ".dmg")).string();

        if (dry_run) {
            std::cout << "pulp ship share plan for " << input << ":\n";
            if (ext == ".app") {
                std::cout << "  1. codesign (hardened runtime) " << input << "\n"
                          << "  2. create DMG → " << dmg_target << "\n"
                          << "  3. codesign DMG\n"
                          << "  4. notarize --path <DMG> + staple\n"
                          << "  5. spctl -a -t open --context context:primary-signature -vv <DMG>\n";
            } else if (ext == ".dmg") {
                std::cout << "  1. codesign (hardened runtime) " << input << "\n"
                          << "  2. notarize --path " << input << " + staple\n"
                          << "  3. spctl -a -t open --context context:primary-signature -vv " << input << "\n";
            } else {
                std::cout << "  1. notarize --path " << input
                          << " + staple  (.pkg already productsigned)\n"
                          << "  2. spctl --assess --type install -vv " << input << "\n";
            }
            std::cout << "  identity: "
                      << (identity.empty() ? "(unset — required for .app/.dmg)"
                                           : identity)
                      << "\n  version : " << version << "\n";
            std::cout << "(--dry-run: nothing signed, packaged, or notarized)\n";
            return 0;
        }

        if (ext != ".pkg" && identity.empty()) {
            std::cerr << "pulp ship share: a Developer ID Application identity is "
                         "required to sign a " << ext << ".\n";
            std::cerr << "  pulp ship share " << input
                      << " --identity \"Developer ID Application: Name (TEAMID)\"\n";
            std::cerr << "  Or: pulp config set signing.apple.identity \"...\"\n";
            return 1;
        }

        fs::create_directories(artifacts);
        std::string artifact;  // the distributable we notarize + verify
        if (ext == ".app") {
            std::cout << "Signing app " << fs::path(input).filename().string()
                      << "...\n";
            if (!pulp::ship::codesign(input, identity, entitlements)) {
                std::cerr << "  FAILED to codesign " << input << "\n";
                return 1;
            }
            std::cout << "Wrapping into DMG → "
                      << fs::path(dmg_target).filename().string() << "...\n";
            if (!pulp::ship::create_dmg(input, dmg_target, stem)) {
                std::cerr << "  FAILED to create DMG\n";
                return 1;
            }
            std::cout << "Signing DMG...\n";
            if (!pulp::ship::codesign(dmg_target, identity, "")) {
                std::cerr << "  FAILED to codesign DMG\n";
                return 1;
            }
            artifact = dmg_target;
        } else if (ext == ".dmg") {
            std::cout << "Signing DMG " << fs::path(input).filename().string()
                      << "...\n";
            if (!pulp::ship::codesign(input, identity, "")) {
                std::cerr << "  FAILED to codesign " << input << "\n";
                return 1;
            }
            artifact = input;
        } else {  // .pkg — installer cert signing happens at build time
            std::cout << "Using pre-signed .pkg as-is (installer cert).\n";
            artifact = input;
        }

        std::vector<std::string> nz_args = {"notarize", "--path", artifact};
        if (!api_key.empty())    { nz_args.push_back("--api-key");    nz_args.push_back(api_key); }
        if (!api_key_id.empty()) { nz_args.push_back("--api-key-id"); nz_args.push_back(api_key_id); }
        if (!api_issuer.empty()) { nz_args.push_back("--api-issuer"); nz_args.push_back(api_issuer); }
        if (!apple_id.empty())   { nz_args.push_back("--apple-id");   nz_args.push_back(apple_id); }
        if (!team_id.empty())    { nz_args.push_back("--team-id");    nz_args.push_back(team_id); }
        if (!password.empty())   { nz_args.push_back("--password");   nz_args.push_back(password); }
        int nz_rc = cmd_ship(nz_args);
        if (nz_rc != 0) {
            std::cerr << "pulp ship share: notarization failed.\n";
            return nz_rc;
        }

        std::cout << "Verifying Gatekeeper acceptance...\n";
        std::string verify_cmd = (ext == ".pkg")
            ? "spctl --assess --type install -vv " + shell_quote(artifact)
            : "spctl -a -t open --context context:primary-signature -vv "
              + shell_quote(artifact);
        if (run(verify_cmd) == 0) {
            std::cout << "\n✓ " << fs::path(artifact).filename().string()
                      << " is signed, notarized, stapled, and Gatekeeper-accepted.\n"
                      << "  Ready to share: " << artifact << "\n";
            return 0;
        }
        std::cerr << "\n✗ Gatekeeper did not accept " << artifact
                  << " — inspect the spctl output above.\n";
        return 1;
#endif
}

    // ── swap-pack: sign a hot-reload UX bundle ────────────────────────────────
static int ship_swap_pack(const std::vector<std::string>& args,
                       const fs::path& root, const fs::path& build_dir) {
    const std::string sub = "swap-pack";
        namespace reload = pulp::format::reload;
        std::string bundle, plugin_id, channel, out, sign_key, repo;
        std::uint64_t pack_version = 1;
        bool yes = false;
        bool backup_github = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--bundle") {
                if (!take_ship_value(args, i, sub, args[i], bundle)) return 2;
            } else if (args[i] == "--plugin-id") {
                if (!take_ship_value(args, i, sub, args[i], plugin_id)) return 2;
            } else if (args[i] == "--channel") {
                if (!take_ship_value(args, i, sub, args[i], channel)) return 2;
            } else if (args[i] == "--out") {
                if (!take_ship_value(args, i, sub, args[i], out)) return 2;
            } else if (args[i] == "--sign-key") {
                if (!take_ship_value(args, i, sub, args[i], sign_key)) return 2;
            } else if (args[i] == "--repo") {
                if (!take_ship_value(args, i, sub, args[i], repo)) return 2;
            } else if (args[i] == "--backup-github") {
                backup_github = true;
            } else if (args[i] == "--pack-version") {
                std::string v;
                if (!take_ship_value(args, i, sub, args[i], v)) return 2;
                pack_version = std::strtoull(v.c_str(), nullptr, 10);
            } else if (args[i] == "--yes") {
                yes = true;
            } else {
                return unknown_ship_arg(sub, args[i]);
            }
        }
        if (bundle.empty() || plugin_id.empty()) {
            std::cerr << "pulp ship swap-pack: --bundle <dir> and --plugin-id <id> are required\n";
            return 2;
        }

        auto built = reload::build_signable_manifest(bundle, plugin_id, pack_version, channel);
        if (!built.ok) {
            std::cerr << "pulp ship swap-pack: " << built.error << "\n";
            return 1;
        }
        std::cout << reload::swap_pack_signing_summary(built.manifest);

        if (!yes) {
            std::cout << "Sign this pack? [y/N] " << std::flush;
            std::string line;
            std::getline(std::cin, line);
            if (line != "y" && line != "Y" && line != "yes") {
                std::cerr << "aborted (no confirmation)\n";
                return 1;
            }
        }

        reload::KeyMaterial key;
        if (!sign_key.empty()) {
            bool generated = false;
            auto k = reload::load_or_generate_key_file(sign_key, generated);
            if (!k || !k->valid()) {
                std::cerr << "pulp ship swap-pack: could not load/generate signing key at "
                          << sign_key << "\n";
                return 1;
            }
            if (generated)
                std::cout << reload::key_generation_banner(reload::KeyRole::Signing, sign_key,
                                                           plugin_id);
            key = *k;
        } else if (auto k = reload_signing_key_from_keychain(plugin_id)) {
            key = *k;
        } else {
            std::cerr << "pulp ship swap-pack: no signing key. On macOS a key is created + "
                         "stored in your keychain automatically; elsewhere pass --sign-key <file>.\n";
            return 2;
        }

        built.manifest.signer_public_key = key.public_key;
        const auto msg = reload::swap_pack_signed_message(built.manifest);
        auto sig = pulp::runtime::ed25519_sign(key.private_key.data(), key.private_key.size(),
                                               msg.data(), msg.size());
        if (!sig) {
            std::cerr << "pulp ship swap-pack: signing failed\n";
            return 1;
        }
        built.manifest.signature = *sig;

        fs::path out_path = out.empty() ? (fs::path(bundle) / "swap-pack.manifest.json")
                                        : fs::path(out);
        std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            std::cerr << "pulp ship swap-pack: cannot write " << out_path.string() << "\n";
            return 1;
        }
        ofs << reload::serialize_swap_pack_manifest(built.manifest);
        std::cout << "Signed swap pack written → " << out_path.string() << "\n";

        if (backup_github) {
            std::string target = repo;
            if (target.empty()) {
                // Default to the bundle's own git origin.
                std::string cmd = "git -C " + shell_quote(bundle) + " remote get-url origin 2>/dev/null";
                if (FILE* p = popen(cmd.c_str(), "r")) {
                    char buf[512];
                    while (fgets(buf, sizeof(buf), p)) target += buf;
                    pclose(p);
                }
                while (!target.empty() && (target.back() == '\n' || target.back() == '\r'))
                    target.pop_back();
            }
            const std::string norm = reload::normalize_github_repo(target);
            if (!reload::github_backup_repo_allowed(target)) {
                std::cerr << "pulp ship swap-pack: refusing to back up the signing key to '"
                          << target << "'. A key may only be published to a plugin's OWN "
                          << "repository (never the core Pulp repo). Pass --repo owner/name.\n";
                return 2;
            }
            if (!yes) {
                std::cout << "Publish this plugin's signing key as a GitHub secret in " << norm
                          << "? Anyone with write access there can sign as you. [y/N] " << std::flush;
                std::string line;
                std::getline(std::cin, line);
                if (line != "y" && line != "Y" && line != "yes") {
                    std::cerr << "backup aborted (no confirmation)\n";
                    return 1;
                }
            }
            const std::string secret =
                reload::reload_github_secret_name(reload::KeyRole::Signing, plugin_id, 1);
            const std::string blob = reload::serialize_key_blob(key);
            // Pipe the key via a 0600 temp file — never on the argv (it is a secret).
            fs::path tmp = fs::temp_directory_path() / (secret + ".secret");
            {
                std::ofstream t(tmp, std::ios::binary | std::ios::trunc);
                t << blob;
            }
            std::error_code pec;
            fs::permissions(tmp, fs::perms::owner_read | fs::perms::owner_write,
                            fs::perm_options::replace, pec);
            std::string gh = "gh secret set " + shell_quote(secret) + " --repo " +
                             shell_quote(norm) + " < " + shell_quote(tmp.string());
            int rc = run(gh);
            fs::remove(tmp, pec);
            if (rc != 0) {
                std::cerr << "pulp ship swap-pack: `gh secret set` failed — is the GitHub CLI "
                             "installed and authenticated (`gh auth status`)?\n";
                return 1;
            }
            std::cout << "Signing key backed up as GitHub secret " << secret << " in " << norm
                      << "\n";
        }
        return 0;
}

int cmd_ship(const std::vector<std::string>& args) {
    // Parse subcommand
    std::string sub = args.empty() ? "help" : args[0];
    // `release` re-enters cmd_ship for its stages; the fix a refusal prints is
    // always the command the user typed.
    if (g_dev_shared_fix.empty()) {
        g_dev_shared_fix = "PULP_DEV_SHARED_UI=0 pulp build --all && pulp ship";
        for (const auto& arg : args) {
            const bool plain =
                !arg.empty() && std::all_of(arg.begin(), arg.end(), [](unsigned char c) {
                    return std::isalnum(c) ||
                           std::string_view("@%+=:,./_-").find(static_cast<char>(c)) !=
                               std::string_view::npos;
                });
            g_dev_shared_fix += " " + (plain ? arg : shell_quote(arg));
        }
    }
    if (sub == "help" || sub == "--help" || sub == "-h")
        return print_ship_help();

    // A Pulp source checkout or an SDK consumer project (pulp.toml, no core/):
    // both build into <root>/build, and ship_support_file() finds the signing
    // script and entitlements in whichever one this is.
    auto root = resolve_active_project_root(nullptr);
    // An appcast describes artifacts that already exist, so given an explicit
    // --output it needs neither a project nor a build directory.
    if (sub == "appcast" && root.empty() &&
        std::find(args.begin(), args.end(), "--output") != args.end())
        return ship_appcast(args, fs::current_path(), {});
    if (root.empty()) {
        std::cerr << "Error: not in a Pulp project directory\n";
        return 1;
    }

    // ── doctor: ensure non-interactive signing + notarization readiness ───────
    // Runs the self-healing keychain/.p8 doctor. Independent of a build dir, so
    // it is handled before the build-dir check below. Flags (--check-online,
    // --print-env, --quiet) pass straight through.
    if (sub == "doctor")
        return ship_doctor(args, root);

    auto build_dir = root / "build";
    bool android_check = false;
    if (sub == "check") {
        for (std::size_t i = 1; i + 1 < args.size(); ++i) {
            if (args[i] == "--target" && args[i + 1] == "android") {
                android_check = true;
                break;
            }
        }
    }
    // swap-pack signs a UX bundle passed explicitly; it needs no configured build.
    // Android signing checks inspect Gradle artifacts and likewise do not need
    // a native CMake build.
    if (sub != "swap-pack" && !android_check &&
        !fs::exists(build_dir / "CMakeCache.txt")) {
        std::cerr << "Build directory not found. Run `pulp build` first.\n";
        return 1;
    }

    // A dev build dir records the developer's on-disk ui.js path; a shipped
    // artifact comes from a build without it. Ship from build-ship/ instead of
    // refusing: the artifact-producing subcommands configure and build it from
    // the dev cache with PULP_DEV_BUILD=OFF, the others read it once it exists.
    // --allow-dev-build keeps the dev dir (sign/package then say so).
    const bool allow_dev_build =
        std::find(args.begin(), args.end(), "--allow-dev-build") != args.end();
    const bool reads_native_build =
        sub != "swap-pack" && sub != "auv3-xcodeproj" && sub != "appcast" && !android_check;
    // `sign --path <artifact>` signs something the caller already built; it
    // reads build-ship/ when that exists but never builds it, so signing one
    // bundle from an in-tree checkout is not a second full build.
    const bool signs_explicit_path =
        sub == "sign" && std::find(args.begin(), args.end(), "--path") != args.end();
    // A dev-shared dir (PULP_DEV_SHARED_UI=ON) loads Pulp from its build tree,
    // so it takes the same route and --allow-dev-build cannot keep it. Only
    // `sign` with a local identity (ad hoc or Apple Development, for a host on
    // this machine) signs it as it is.
    std::string sign_identity;
    for (std::size_t i = 1; i + 1 < args.size(); ++i)
        if (args[i] == "--identity")
            sign_identity = args[i + 1];
    const bool dev_shared = pulp::cli::build_dir_is_dev_shared(build_dir) &&
                            !(sub == "sign" && pulp::cli::is_local_signing_identity(sign_identity));
    if (reads_native_build &&
        ((!allow_dev_build && pulp::cli::build_dir_is_dev_build(build_dir)) || dev_shared)) {
        const auto ship_dir = pulp::cli::ship_build_dir(root);
        const std::string why = dev_shared
                                    ? "links plug-ins against the development-only shared runtime "
                                      "(PULP_DEV_SHARED_UI=ON)"
                                    : "is a dev build (PULP_DEV_BUILD=ON)";
        if ((sub == "sign" && !signs_explicit_path) || sub == "package" || sub == "release") {
            if (int rc = ensure_ship_build(root, build_dir, ship_dir, dev_shared); rc != 0)
                return rc;
            build_dir = ship_dir;
        } else if (signs_explicit_path && !fs::exists(ship_dir / "CMakeCache.txt")) {
            // The named artifact is signed as given; the dev build dir only
            // supplies build metadata (entitlements), and nothing is built.
        } else if (fs::exists(ship_dir / "CMakeCache.txt")) {
            std::cout << "pulp ship " << sub << ": " << build_dir.filename().string() << "/ " << why
                      << "; reading " << ship_dir.filename().string() << "/\n";
            build_dir = ship_dir;
        } else if (sub == "check") {
            std::cout << "pulp ship check: " << build_dir.filename().string() << "/ " << why
                      << "; `pulp ship sign` and "
                         "`pulp ship package` build and ship "
                      << ship_dir.filename().string() << "/ instead (not built yet)\n";
        } else {
            std::cerr << "pulp ship " << sub << ": " << build_dir.string() << " " << why << " and "
                      << ship_dir.string() << " has not been built yet.\n"
                      << "  Run `pulp ship package` (or `pulp ship sign`) first: it configures "
                         "and builds the shippable build there."
                      << (dev_shared ? "\n"
                                     : " Pass --allow-dev-build to read the dev build instead.\n");
            return 1;
        }
    }

    if (sub == "package" || sub == "notarize" || sub == "release" || sub == "share") {
        std::string distribution_error;
        if (!pulp::cli::sdk_allows_distribution(build_dir, distribution_error)) {
            std::cerr << "Error: " << distribution_error << ".\n";
            return 1;
        }
    }
    // `sign` decides once it knows the identity (see ship_sign).
    if (sub == "package" || sub == "notarize" || sub == "release" || sub == "share") {
        if (int rc = refuse_dev_shared_build(build_dir); rc != 0)
            return rc;
    }

    if (sub == "sign")           return ship_sign(args, root, build_dir);
    if (sub == "package")        return ship_package(args, root, build_dir);
    if (sub == "check")          return ship_check(args, root, build_dir);
    if (sub == "notarize")       return ship_notarize(args, root, build_dir);
    if (sub == "release")        return ship_release(args, root, build_dir);
    if (sub == "auv3-xcodeproj") return ship_auv3_xcodeproj(args, root, build_dir);
    if (sub == "appcast")        return ship_appcast(args, root, build_dir);
    if (sub == "share")          return ship_share(args, root, build_dir);
    if (sub == "swap-pack")      return ship_swap_pack(args, root, build_dir);

    std::cerr << "pulp ship: unknown subcommand: " << sub << "\n";
    return 2;
}
