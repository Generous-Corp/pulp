# Runtime environment

What a Pulp processor can learn about the program it runs in, and where each
answer comes from.

## Plugin runtime context

`Processor::runtime_context()` (header `pulp/format/runtime_context.hpp`)
tells a processor which wrapper hosts it, what kind of program embeds it, and
which host the wrapper is talking to:

```cpp
namespace pulp::format {
enum class WrapperFormat { none, standalone, vst3, au_v2, au_v3, clap, aax, lv2, wam, webclap };
enum class Embedding     { plugin, standalone_app, offline_tool };

struct RuntimeContext {
    WrapperFormat format;
    Embedding     embedding;
    HostInfo      host;                  // HostType + HostVersion
    std::string   host_reported_name;    // what the host says it is; may be empty
    std::string   host_reported_version;
};
}
```

A sampler that should load everything up front when it is rendered offline,
but stream when it is live:

```cpp
void MyPlugin::prepare(const PrepareContext&) {
    const auto& rt = runtime_context();
    preload_all_samples_ = rt.embedding == Embedding::offline_tool;   // app policy
}
```

This example is compiled and run by `test/test_runtime_context.cpp`.

### Who sets it, and when

Each owner publishes the context once, right after creating the processor and
before any other call into it, so it is already correct in
`define_parameters()`, `prepare()`, `process()` and `create_view()`.

| Owner | `format` | `embedding` | `host_reported_name` / `host_reported_version` |
|---|---|---|---|
| CLAP adapter | `clap` | `plugin` | `clap_host::name` / `clap_host::version` |
| WebCLAP build of the CLAP adapter | `webclap` | `plugin` | `clap_host::name` / `clap_host::version` |
| VST3 adapter | `vst3` | `plugin` | `IHostApplication::getName` / empty |
| AU v2 adapters (effect, instrument, MIDI processor) | `au_v2` | `plugin` | the in-process host's bundle identifier / empty |
| AU v3 adapter | `au_v3` | `plugin` | the AU v3 wrapper identifier for this instance / empty |
| AAX runtime | `aax` | `plugin` | empty |
| LV2 entry | `lv2` | `plugin` (`offline_tool` while writing the bundle manifest) | empty |
| WAM bridge | `wam` | `plugin` | empty |
| `StandaloneApp` | `standalone` | `standalone_app` | empty |
| `HeadlessHost` (and so `RenderScenario`, `OfflineRenderHost`, `ValidationHarness`, `.pulpset` replay, in-tree `pulp audio render`) | `none` | `offline_tool` | empty |
| CLAP scan-time descriptor probe (`clap_entry.hpp`, plug-ins without a static descriptor) | `clap` / `webclap` | `offline_tool` | empty (no host detection) |
| Swift bridge `pulp_plugin_info()` probe | `none` | `offline_tool` | empty (no host detection) |

A processor nothing published a context for (one a unit test drives directly)
reads a default context: `WrapperFormat::none`, `Embedding::plugin`, unknown
host. `has_runtime_context()` tells the two apart.

A bundle that `pulp audio render --plugin` loads through `PluginSlot` runs its
own format adapter, so it reports that format with `Embedding::plugin`: the
renderer cannot reach into another binary's processor.

Hot reload does not pass the context on yet. The reloadable shell is the
processor the adapter publishes for; the logic processors it loads (the initial
one and each reload candidate) are separate `Processor` objects, often in
another image, and read the default context. Read the shell's context and hand
the logic what it needs until this is wired.

### Contract

- **Set once.** A second `set_runtime_context()` returns `false`, keeps the
  first context, and asserts in debug builds. A host re-preparing the plug-in
  does not touch it.
- **Readable from any thread.** The published context is never modified, the
  returned reference stays valid for the processor's lifetime, and the lookup
  neither locks nor allocates, so reading its fields (strings included) on the
  audio thread is safe. The first 2048 live contexts in one binary sit in a
  hashed table; beyond that they go to append-only overflow segments that
  readers walk without locking. A lookup that reaches the overflow scans every
  overflow slot, and the segments stay allocated until the process exits.
  Caching the reference in `prepare()` avoids the lookup on the audio thread
  altogether.
- **`Processor`'s layout is unchanged.** The context lives in a side table
  keyed by the processor's address, like the editor-resize handlers, so
  plug-ins built against an earlier header keep working.

### How the host is resolved

`make_runtime_context()` fills `host`:

1. `Embedding::standalone_app` is `HostType::Standalone`. Nothing else
   produces that value: no process name means "Pulp standalone".
2. A host-reported name that classifies to a known host wins. Its version comes
   from the reported version string when that parses.
3. `au_v3` reads the AU v3 wrapper identity for this instance. It is never taken
   from a process-wide cache, because the wrapper may not be known yet when the
   first instance is created.
4. Otherwise the process-wide `detect_host_info()` answers. It classifies the
   process once (`call_once`) and returns the cached answer afterwards;
   `reset_host_detection_for_test()` and `host_detection_count_for_test()` are
   the test seams.

### Seeing what a host resolved

Set `PULP_RUNTIME_CONTEXT_LOG=<file>` before launching a host and every
resolved context is appended to that file as one line, for example:

```text
format=clap embedding=plugin host.type=REAPER host.version=7.12.0 host_reported_name="REAPER" host_reported_version="7.12"
```

It is meant for a run inside a real host, whose own stdout may not be kept.
Unset, it costs one environment lookup per plug-in instance. Its limits:

- Strings are written verbatim, without escaping. A host name containing a
  quote or a newline makes that line ambiguous; it is a diagnostic, not a
  format to parse strictly.
- A file that cannot be opened (a sandboxed AU v3 extension, a read-only
  path) is skipped silently, so an empty or missing file proves nothing by
  itself. Check that the host process may write to the path.
- It records contexts built by `make_runtime_context()`. The WAM bridge and the
  scan-time probes build theirs directly and do not appear.

### Editor host kind

`Processor::editor_host_kind()` is derived from the embedding: only
`Embedding::standalone_app` reads as `EditorHostKind::standalone`. It is a
lock-free read. `set_editor_host_kind()` remains for existing callers; marking a
fresh processor `standalone` publishes a standalone-app context, and a kind that
contradicts a published context is refused like any other rewrite.

### Host quirks

Host accommodations (`host_quirks.hpp`) stay inside the adapters. Each adapter
resolves its quirks from the host in the context it published, so the
processor and the adapter agree on which host this is. The context is identity,
not workaround policy: a processor should not branch on `HostType` to work
around host bugs that belong in a quirk.
