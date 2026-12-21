// GPU-diagnostics sink: counter contract, message bounding, and the polite
// Skia log-handler install. No GPU device is created — every case here is about
// the sink's own observable state.
#include <catch2/catch_test_macros.hpp>

#include <pulp/render/gpu_diagnostics.hpp>
#include <pulp/render/gpu_startup_report.hpp>
#include <pulp/runtime/trace.hpp>

#if defined(PULP_TEST_SKIA_IN_PROVIDER)
#include <gpu_runtime/gpu_host_hooks.hpp>
#endif

#include "support/stderr_capture.hpp"
#include "support/portable_env.hpp"

#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <string>
#include <string_view>

// In a Vellum-UI tree Skia lives inside Vellum's provider library, which keeps
// SkLogHandler internal and installs its own log bridge, so these cases cannot
// reach the handler there (PULP_TEST_SKIA_IN_PROVIDER).
#if defined(PULP_HAS_SKIA) && PULP_HAS_SKIA && !defined(PULP_TEST_SKIA_IN_PROVIDER) &&             \
    __has_include("include/utils/SkLogHandler.h")
#define PULP_TEST_HAS_SK_LOG_HANDLER 1
#include "include/utils/SkLogHandler.h"
#else
#define PULP_TEST_HAS_SK_LOG_HANDLER 0
#endif

using namespace pulp::render;
#if !defined(_WIN32)
using pulp::test::StderrCapture;
#endif

namespace {

void set_opt_in(const char* value) {
#if defined(PULP_TEST_SKIA_IN_PROVIDER)
    constexpr auto variable = "VELLUM_GPU_LOG_BRIDGE";
#else
    constexpr auto variable = "PULP_GPU_LOG_BRIDGE";
#endif
    if (value == nullptr) {
        pulp::test::unset_env_var(variable);
    } else {
        pulp::test::set_env_var(variable, value);
    }
}

} // namespace

TEST_CASE("GPU diagnostic severities carry distinct stable labels", "[gpu][diagnostics]") {
    std::set<std::string> labels;
    for (auto severity : {GpuDiagnosticSeverity::info, GpuDiagnosticSeverity::warning,
                          GpuDiagnosticSeverity::error, GpuDiagnosticSeverity::fatal}) {
        const std::string label = to_string(severity);
        REQUIRE_FALSE(label.empty());
        REQUIRE(label != "unknown");
        labels.insert(label);
    }
    REQUIRE(labels.size() == 4);
}

TEST_CASE("Skia log-bridge statuses carry distinct stable labels", "[gpu][diagnostics]") {
    std::set<std::string> labels;
    for (auto status :
         {SkiaLogBridgeStatus::not_attempted, SkiaLogBridgeStatus::installed,
          SkiaLogBridgeStatus::declined_handler_present, SkiaLogBridgeStatus::declined_not_enabled,
          SkiaLogBridgeStatus::unavailable_no_skia}) {
        const std::string label = to_string(status);
        REQUIRE_FALSE(label.empty());
        REQUIRE(label != "unknown");
        labels.insert(label);
    }
    REQUIRE(labels.size() == 5);
}

TEST_CASE("emit_gpu_diagnostic counts every record it is handed", "[gpu][diagnostics]") {
    const auto before = gpu_diagnostics_stats();

    emit_gpu_diagnostic(GpuDiagnosticSeverity::error, "dawn.uncaptured_error",
                        "Validation error: buffer is destroyed");
    emit_gpu_diagnostic(GpuDiagnosticSeverity::fatal, "dawn.device_lost", "device lost");

    const auto after = gpu_diagnostics_stats();
    REQUIRE(after.emitted == before.emitted + 2);

    // `traced` is what separates "the call site never ran" from "the call site
    // ran in a build that compiles the trace macros out".
    if constexpr (pulp::runtime::kTracingEnabled) {
        REQUIRE(after.traced == before.traced + 2);
    } else {
        REQUIRE(after.traced == before.traced);
        REQUIRE(after.traced == 0);
    }
}

TEST_CASE("emit_gpu_diagnostic accepts a null source and an empty message", "[gpu][diagnostics]") {
    const auto before = gpu_diagnostics_stats();
    emit_gpu_diagnostic(GpuDiagnosticSeverity::info, nullptr, std::string_view{});
    const auto after = gpu_diagnostics_stats();
    REQUIRE(after.emitted == before.emitted + 1);
    REQUIRE(after.truncated == before.truncated);
}

TEST_CASE("emit_gpu_diagnostic bounds an oversized message instead of allocating",
          "[gpu][diagnostics]") {
    const std::string fits(kGpuDiagnosticMessageLimit, 'a');
    const std::string overflows(kGpuDiagnosticMessageLimit + 1, 'b');

    auto before = gpu_diagnostics_stats();
    emit_gpu_diagnostic(GpuDiagnosticSeverity::warning, "dawn.uncaptured_error", fits);
    auto after = gpu_diagnostics_stats();
    REQUIRE(after.truncated == before.truncated);

    before = after;
    emit_gpu_diagnostic(GpuDiagnosticSeverity::warning, "dawn.uncaptured_error", overflows);
    after = gpu_diagnostics_stats();
    REQUIRE(after.truncated == before.truncated + 1);
    REQUIRE(after.emitted == before.emitted + 1);
}

// A build-configuration parity check, not a behavioural one: this translation
// unit and the library must agree about whether the Skia handler was compiled
// in. It fails only when the two disagree — a test target that lost
// PULP_HAS_SKIA while the library kept it would report a bridge that callers
// here cannot reach. It deliberately proves nothing about what the bridge does;
// the install and forwarding cases below carry that.
TEST_CASE("the Skia log bridge agrees with this build about its own presence",
          "[gpu][diagnostics]") {
#if PULP_TEST_HAS_SK_LOG_HANDLER || defined(PULP_TEST_SKIA_IN_PROVIDER)
    // In a Vellum-UI tree the provider library carries Skia and registers its
    // own bridge, so the library reports one although this unit cannot reach
    // SkLogHandler.
    REQUIRE(skia_log_bridge_available());
#else
    REQUIRE_FALSE(skia_log_bridge_available());
#endif
}

TEST_CASE("the Skia log-bridge opt-in follows the environment", "[gpu][diagnostics]") {
    set_opt_in("1");
    REQUIRE(skia_log_bridge_enabled());
    set_opt_in("true");
    REQUIRE(skia_log_bridge_enabled());

    // An explicit off wins even in a tracing build, so a tracing run can still
    // leave a host's Skia logging alone.
    set_opt_in("0");
    REQUIRE_FALSE(skia_log_bridge_enabled());
    set_opt_in("off");
    REQUIRE_FALSE(skia_log_bridge_enabled());

#if defined(PULP_TEST_SKIA_IN_PROVIDER)
    const bool default_enabled = gpu_runtime::trace_sink_installed();
#else
    constexpr bool default_enabled = pulp::runtime::kTracingEnabled;
#endif
    set_opt_in("maybe");
    REQUIRE(skia_log_bridge_enabled() == default_enabled);

    set_opt_in(nullptr);
    REQUIRE(skia_log_bridge_enabled() == default_enabled);
}

TEST_CASE("an absent opt-in declines without installing", "[gpu][diagnostics]") {
    set_opt_in("0");
    const auto before = skia_log_bridge_state();
    const auto status = install_skia_log_bridge_if_enabled();

    if (before.status == SkiaLogBridgeStatus::not_attempted) {
        REQUIRE(status == SkiaLogBridgeStatus::declined_not_enabled);
        REQUIRE(skia_log_bridge_state().status == SkiaLogBridgeStatus::declined_not_enabled);
    }
    // A declined opt-in can never be the thing that installs a handler.
    REQUIRE((status != SkiaLogBridgeStatus::installed ||
             before.status == SkiaLogBridgeStatus::installed));
    set_opt_in(nullptr);
}

TEST_CASE("an explicit install reports a terminal, idempotent outcome", "[gpu][diagnostics]") {
    const auto first = install_skia_log_bridge();

    // "Not attempted" and "not enabled" are both non-answers; an explicit
    // install must never leave the bridge in one.
    REQUIRE(first != SkiaLogBridgeStatus::not_attempted);
    REQUIRE(first != SkiaLogBridgeStatus::declined_not_enabled);

    if (skia_log_bridge_available()) {
        REQUIRE((first == SkiaLogBridgeStatus::installed ||
                 first == SkiaLogBridgeStatus::declined_handler_present));
    } else {
        REQUIRE(first == SkiaLogBridgeStatus::unavailable_no_skia);
    }

    REQUIRE(install_skia_log_bridge() == first);
    REQUIRE(skia_log_bridge_state().status == first);
}

TEST_CASE("a log-text budget admits the first N records and counts the rest",
          "[gpu][diagnostics]") {
    LogTextBudget budget(3);
    REQUIRE(budget.admitted() == 0);
    REQUIRE(budget.suppressed() == 0);
    REQUIRE(budget.admit());
    REQUIRE(budget.admit());
    REQUIRE(budget.admit());
    REQUIRE_FALSE(budget.admit());
    REQUIRE_FALSE(budget.admit());
    REQUIRE(budget.admitted() == 3);
    REQUIRE(budget.suppressed() == 2);

    LogTextBudget none(0);
    REQUIRE_FALSE(none.admit());
    REQUIRE(none.suppressed() == 1);
}

TEST_CASE("the adapter line carries every AdapterInfo field", "[gpu][diagnostics][startup-log]") {
    GpuSurface::AdapterInfo info;
    info.available = true;
    info.adapter_type = GpuSurface::AdapterType::integrated_gpu;
    info.null_backend = false;
    info.backend_type = "Metal";
    info.name = "Apple M3 Max";
    info.vendor = "apple";
    info.architecture = "metal-3";
    info.description = "Metal driver on macOS Version 26.1";

    REQUIRE(format_gpu_adapter_line(info) ==
            "GpuSurface: adapter name=\"Apple M3 Max\" vendor=\"apple\" "
            "architecture=\"metal-3\" description=\"Metal driver on macOS Version 26.1\" "
            "type=integrated backend=Metal null=false");

    info.adapter_type = GpuSurface::AdapterType::cpu;
    info.null_backend = true;
    info.backend_type = "Null";
    const auto null_line = format_gpu_adapter_line(info);
    REQUIRE(null_line.find(" type=cpu backend=Null null=true") != std::string::npos);
}

TEST_CASE("the adapter line keeps a hostile driver string on one line and in its field",
          "[gpu][diagnostics][startup-log]") {
    GpuSurface::AdapterInfo info;
    info.name = "evil\" type=discrete\nGpuSurface: forged";
    info.vendor = "back\\slash";
    const auto line = format_gpu_adapter_line(info);
    REQUIRE(line.find('\n') == std::string::npos);
    REQUIRE(line.find("name=\"evil\\\" type=discrete GpuSurface: forged\"") != std::string::npos);
    REQUIRE(line.find("vendor=\"back\\\\slash\"") != std::string::npos);
    // The only real type field is the one the formatter wrote.
    REQUIRE(line.find(" type=unknown ") != std::string::npos);
}

TEST_CASE("adapter type labels are distinct and stable", "[gpu][diagnostics][startup-log]") {
    REQUIRE(std::string(adapter_type_label(GpuSurface::AdapterType::integrated_gpu)) == "integrated");
    REQUIRE(std::string(adapter_type_label(GpuSurface::AdapterType::discrete_gpu)) == "discrete");
    REQUIRE(std::string(adapter_type_label(GpuSurface::AdapterType::cpu)) == "cpu");
    REQUIRE(std::string(adapter_type_label(GpuSurface::AdapterType::unknown)) == "unknown");
}

TEST_CASE("the startup line prints each stage in ms and n/a for an unmeasured one",
          "[gpu][diagnostics][startup-log]") {
    GpuStartupReport report;
    report.surface.instance_ms = 0.44;
    report.surface.adapter_ms = 12.06;
    report.surface.device_ms = 8.3;
    report.surface.surface_ms = 1.0;
    report.graphite_ms = 20.51;
    report.first_frame_ms = 95.25;
    REQUIRE(format_gpu_startup_line(report) ==
            "GpuSurface: startup_ms instance=0.4 adapter=12.1 device=8.3 surface=1.0 "
            "graphite=20.5 first_frame=95.2");

    REQUIRE(format_gpu_startup_line(GpuStartupReport{}) ==
            "GpuSurface: startup_ms instance=n/a adapter=n/a device=n/a surface=n/a "
            "graphite=n/a first_frame=n/a");
}

TEST_CASE("the diagnostics line distinguishes not-wired from nothing-logged",
          "[gpu][diagnostics][startup-log]") {
    SkiaLogBridgeState bridge;
    bridge.status = SkiaLogBridgeStatus::installed;
    bridge.records_forwarded = 3;
    bridge.text_suppressed = 0;
    GpuDiagnosticsStats stats;
    stats.emitted = 5;
    stats.truncated = 1;
    REQUIRE(format_gpu_diagnostics_line(bridge, stats) ==
            "GpuDiagnostics: skia_bridge=installed skia_records=3 gpu_diagnostics_emitted=5 "
            "truncated=1 skia_text_suppressed=0");

    bridge.status = SkiaLogBridgeStatus::declined_not_enabled;
    bridge.records_forwarded = 0;
    REQUIRE(format_gpu_diagnostics_line(bridge, GpuDiagnosticsStats{}) ==
            "GpuDiagnostics: skia_bridge=declined_not_enabled skia_records=0 "
            "gpu_diagnostics_emitted=0 truncated=0 skia_text_suppressed=0");
}

#if !defined(_WIN32)
TEST_CASE("the diagnostics summary logs the process's own bridge state",
          "[gpu][diagnostics][startup-log]") {
    StderrCapture capture;
    log_gpu_diagnostics_summary();
    const auto text = capture.text();
    const auto expected =
        format_gpu_diagnostics_line(skia_log_bridge_state(), gpu_diagnostics_stats());
    INFO(text);
    REQUIRE(text.find(expected) != std::string::npos);
}
#endif

#if PULP_TEST_HAS_SK_LOG_HANDLER
namespace {

void log_through_skia(SkLogHandler& handler, SkLogPriority priority, const char* format, ...) {
    va_list args;
    va_start(args, format);
    handler.onLog(priority, format, args);
    va_end(args);
}

} // namespace

TEST_CASE("an installed Skia handler forwards records into the same sink", "[gpu][diagnostics]") {
    if (install_skia_log_bridge() != SkiaLogBridgeStatus::installed) {
        // Declining is correct behaviour, but it leaves the forwarding path
        // unexercised: report that honestly rather than as a pass.
        SKIP("another SkLogHandler owns this process, so forwarding is unverifiable here");
    }

    auto handler = SkLogHandler::GetInstance();
    REQUIRE(handler != nullptr);

    const auto sink_before = gpu_diagnostics_stats();
    const auto bridge_before = skia_log_bridge_state();

    log_through_skia(*handler, SkLogPriority::kError, "graphite: %s failed (%d)", "submit", 7);

    const auto bridge_after = skia_log_bridge_state();
    const auto sink_after = gpu_diagnostics_stats();
    REQUIRE(bridge_after.records_forwarded == bridge_before.records_forwarded + 1);
    REQUIRE(sink_after.emitted == sink_before.emitted + 1);
}

#if !defined(_WIN32)
TEST_CASE("an installed Skia handler also writes the record to the text log",
          "[gpu][diagnostics][startup-log]") {
    if (install_skia_log_bridge() != SkiaLogBridgeStatus::installed)
        SKIP("another SkLogHandler owns this process, so forwarding is unverifiable here");
    auto handler = SkLogHandler::GetInstance();
    REQUIRE(handler != nullptr);
    if (skia_log_bridge_state().text_logged >= kSkiaLogTextLimit)
        SKIP("this process already spent the Skia text budget");

    StderrCapture capture;
    log_through_skia(*handler, SkLogPriority::kWarning, "graphite: %s stalled (%d)\n", "atlas", 3);
    const auto text = capture.text();
    INFO(text);
    REQUIRE(text.find("[pulp:warn]  skia: [warning] graphite: atlas stalled (3)\n") !=
            std::string::npos);
}

TEST_CASE("the Skia text copy stops at its budget and counts what it dropped",
          "[gpu][diagnostics][startup-log]") {
    if (install_skia_log_bridge() != SkiaLogBridgeStatus::installed)
        SKIP("another SkLogHandler owns this process, so forwarding is unverifiable here");
    auto handler = SkLogHandler::GetInstance();
    REQUIRE(handler != nullptr);

    const auto before = skia_log_bridge_state();
    const std::uint64_t pushed = kSkiaLogTextLimit + 7;
    StderrCapture capture;
    for (std::uint64_t i = 0; i < pushed; ++i)
        log_through_skia(*handler, SkLogPriority::kInfo, "record %llu",
                         static_cast<unsigned long long>(i));
    log_gpu_diagnostics_summary();
    const auto text = capture.text();

    const auto after = skia_log_bridge_state();
    // Every record still reaches the sink; only the text copy is bounded.
    REQUIRE(after.records_forwarded == before.records_forwarded + pushed);
    REQUIRE(after.text_logged == kSkiaLogTextLimit);
    REQUIRE(after.text_suppressed == before.text_suppressed + before.text_logged + pushed -
                                         kSkiaLogTextLimit);

    std::size_t copies = 0;
    for (auto at = text.find("skia: [info] record "); at != std::string::npos;
         at = text.find("skia: [info] record ", at + 1))
        ++copies;
    REQUIRE(copies == kSkiaLogTextLimit - before.text_logged);
    REQUIRE(text.find("skia: " + std::to_string(after.text_suppressed) +
                      " more records suppressed") != std::string::npos);
    REQUIRE(text.find("skia_text_suppressed=" + std::to_string(after.text_suppressed)) !=
            std::string::npos);
}
#endif
#endif // PULP_TEST_HAS_SK_LOG_HANDLER
