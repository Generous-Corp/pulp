#pragma once

/// @file runtime_context.hpp
/// Where a processor runs: which plug-in wrapper hosts it, whether it is a
/// plug-in, the Pulp standalone app or an offline tool, and which host the
/// wrapper believes it is talking to.
///
/// A format adapter publishes one `RuntimeContext` per processor instance,
/// once, before the first callback into the processor (`define_parameters`,
/// `prepare`, `process`, `create_view`). It is never written again: a host
/// re-preparing the plug-in does not touch it. Read it through
/// `Processor::runtime_context()`.
///
/// @code
/// void MyPlugin::prepare(const PrepareContext&) {
///     const auto& rt = runtime_context();
///     preload_all_samples_ = rt.embedding == Embedding::offline_tool;
/// }
/// @endcode

#include <pulp/format/host_version.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace pulp::format {

/// The plug-in wrapper (or app shell) that owns the processor.
///
/// `none` means no wrapper: the processor is driven directly (HeadlessHost,
/// RenderScenario, a unit test), or nothing has published a context yet.
enum class WrapperFormat : std::uint8_t {
    none,
    standalone,
    vst3,
    au_v2,
    au_v3,
    clap,
    aax,
    lv2,
    wam,
    webclap,
};

/// What kind of program the processor is embedded in.
///
/// `plugin`: a host (a DAW, a validator, a scanner) loaded the plug-in.
/// `standalone_app`: the Pulp standalone app owns the processor and its window.
/// `offline_tool`: an offline renderer owns the processor (`pulp audio render`
/// of an in-tree processor, RenderScenario, a bake), with no audio device.
enum class Embedding : std::uint8_t { plugin, standalone_app, offline_tool };

struct RuntimeContext {
    WrapperFormat format = WrapperFormat::none;
    Embedding embedding = Embedding::plugin;
    /// The host as Pulp classifies it. A name the host reports about itself
    /// wins over the process-name heuristic; `HostType::Standalone` is set
    /// exactly when `embedding` is `standalone_app`.
    HostInfo host;
    /// What the host says it is, verbatim, when the format has a channel for
    /// it: CLAP `clap_host::name`, VST3 `IHostApplication::getName`, the AU
    /// host's bundle identifier. Empty when the host reports nothing.
    std::string host_reported_name;
    /// The host's self-reported version string (CLAP `clap_host::version`).
    /// Empty when the format has no such channel.
    std::string host_reported_version;
};

/// Stable lowercase name ("vst3", "au_v2", ...) for logs and reports.
std::string_view wrapper_format_name(WrapperFormat format) noexcept;

/// Stable lowercase name ("plugin", "standalone_app", "offline_tool").
std::string_view embedding_name(Embedding embedding) noexcept;

/// Resolve the host for a wrapper and build the context an adapter publishes.
///
/// - `standalone_app` resolves to `HostType::Standalone` without consulting
///   the process.
/// - A non-empty @p host_reported_name that classifies to a known host wins.
///   @p host_reported_version is parsed for its version when it has one.
/// - `au_v3` resolves the AU v3 wrapper identity for this call (one plug-in
///   instance), never from a process-wide cache: the wrapper may not be known
///   when the first instance is created. The identifier is recorded as
///   `host_reported_name` when the caller passed none.
/// - `au_v2` records the in-process host's bundle identifier as
///   `host_reported_name` when the caller passed none.
/// - Everything else falls back to the process-wide `detect_host_info()`.
RuntimeContext make_runtime_context(WrapperFormat format, Embedding embedding,
                                    std::string host_reported_name = {},
                                    std::string host_reported_version = {});

} // namespace pulp::format
