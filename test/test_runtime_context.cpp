// Processor::runtime_context(): published once per instance before the first
// callback, never rewritten, read lock-free; the process-wide host detection
// it falls back to runs once; standalone and offline embeddings are explicit.

#include <catch2/catch_test_macros.hpp>

#include <pulp/format/detail/utf16_to_utf8.hpp>
#include <pulp/format/headless.hpp>
#include <pulp/format/host_type.hpp>
#include <pulp/format/host_version.hpp>
#include <pulp/format/processor.hpp>
#include <pulp/format/runtime_context.hpp>
#include <pulp/state/store.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace pulp;
using namespace pulp::format;

namespace {

class PlainProcessor : public Processor {
  public:
    PluginDescriptor descriptor() const override {
        PluginDescriptor d;
        d.name = "RuntimeContextProbe";
        d.manufacturer = "PulpTest";
        d.bundle_id = "com.pulp.test.runtime-context";
        d.input_buses = {{"In", 2}};
        d.output_buses = {{"Out", 2}};
        return d;
    }
    void define_parameters(state::StateStore&) override {}
    void prepare(const PrepareContext&) override {}
    void process(audio::BufferView<float>&, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const ProcessContext&) override {}
};

// What the processor saw at its first callback.
struct FirstCallbackSeen {
    bool had_context = false;
    WrapperFormat format = WrapperFormat::none;
    Embedding embedding = Embedding::plugin;
};
FirstCallbackSeen g_seen;

class RecordingProcessor : public PlainProcessor {
  public:
    void define_parameters(state::StateStore&) override {
        g_seen.had_context = has_runtime_context();
        g_seen.format = runtime_context().format;
        g_seen.embedding = runtime_context().embedding;
    }
};

std::unique_ptr<Processor> make_recording_processor() {
    return std::make_unique<RecordingProcessor>();
}

std::atomic<int> g_rewrites{0};
void count_rewrite(const void*) {
    g_rewrites.fetch_add(1);
}

// Installs a counting rewrite handler, so a refused second write is observable
// instead of asserting, and restores the previous one.
struct ScopedRewriteCounter {
    ScopedRewriteCounter()
        : previous(detail::runtime_context_rewrite_handler.exchange(&count_rewrite)) {
        g_rewrites = 0;
    }
    ~ScopedRewriteCounter() {
        detail::runtime_context_rewrite_handler.store(previous);
    }
    detail::RuntimeContextRewriteHandler previous;
};

RuntimeContext context_for(WrapperFormat format, Embedding embedding, std::string name = {}) {
    RuntimeContext context;
    context.format = format;
    context.embedding = embedding;
    context.host_reported_name = std::move(name);
    return context;
}

void set_env(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value)
        ::setenv(name, value, 1);
    else
        ::unsetenv(name);
#endif
}

class ScopedEnv {
  public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* prior = std::getenv(name)) {
            had_ = true;
            prior_ = prior;
        }
        set_env(name, value);
    }
    ~ScopedEnv() {
        set_env(name_.c_str(), had_ ? prior_.c_str() : nullptr);
    }

  private:
    std::string name_;
    std::string prior_;
    bool had_ = false;
};

} // namespace

TEST_CASE("A processor no adapter configured reads the default context",
          "[format][runtime-context]") {
    PlainProcessor p;
    CHECK_FALSE(p.has_runtime_context());
    CHECK(p.runtime_context().format == WrapperFormat::none);
    CHECK(p.runtime_context().embedding == Embedding::plugin);
    CHECK(p.runtime_context().host.type == HostType::Unknown);
    CHECK(p.runtime_context().host_reported_name.empty());
    CHECK(p.editor_host_kind() == EditorHostKind::plugin);
}

TEST_CASE("The runtime context is written once; a second write is refused",
          "[format][runtime-context]") {
    ScopedRewriteCounter rewrites;
    PlainProcessor p;
    REQUIRE(p.set_runtime_context(context_for(WrapperFormat::clap, Embedding::plugin, "REAPER")));
    const RuntimeContext* first = &p.runtime_context();
    CHECK(g_rewrites == 0);

    CHECK_FALSE(
        p.set_runtime_context(context_for(WrapperFormat::vst3, Embedding::offline_tool, "Other")));
    CHECK(g_rewrites == 1);

    // The first context stays, at the same address, so a reference taken
    // before the refused write is still the live one.
    CHECK(&p.runtime_context() == first);
    CHECK(p.runtime_context().format == WrapperFormat::clap);
    CHECK(p.runtime_context().embedding == Embedding::plugin);
    CHECK(p.runtime_context().host_reported_name == "REAPER");
}

TEST_CASE("Each processor reads its own context, past the lock-free slot capacity",
          "[format][runtime-context]") {
    // More live processors than the hashed table plus one overflow segment
    // hold, so the slots, the first segment and a second segment all carry
    // contexts.
    const std::size_t baseline = detail::runtime_context_published_count_for_test();
    const std::size_t count =
        detail::kRuntimeContextSlots + detail::kRuntimeContextSegmentSlots + 16;
    std::vector<std::unique_ptr<PlainProcessor>> processors;
    processors.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        processors.push_back(std::make_unique<PlainProcessor>());
        REQUIRE(processors.back()->set_runtime_context(
            context_for(WrapperFormat::vst3, Embedding::plugin, std::to_string(i))));
    }
    CHECK(detail::runtime_context_published_count_for_test() == baseline + count);
    auto* first_segment = detail::runtime_context_overflow_head.load();
    REQUIRE(first_segment != nullptr);
    CHECK(first_segment->next.load() != nullptr);
    for (std::size_t i = 0; i < count; ++i) {
        INFO(i);
        REQUIRE(processors[i]->runtime_context().host_reported_name == std::to_string(i));
    }
    processors.clear();
    CHECK(detail::runtime_context_published_count_for_test() == baseline);
}

TEST_CASE("Concurrent publish and release across the slot boundary never disturbs a reader",
          "[format][runtime-context][rt-safety][stress]") {
    // Stable processors are published first; reader threads then spin on
    // their contexts while writer threads repeatedly publish, verify and
    // release batches large enough that, together, the live count crosses the
    // hashed-table capacity into the overflow segments every round.
    constexpr std::size_t kStable = 64;
    constexpr int kReaders = 4;
    constexpr int kWriters = 4;
    constexpr int kRounds = 40;
    const std::size_t batch = detail::kRuntimeContextSlots / kWriters + 128;

    // Half the stable processors land in the hashed table; the other half are
    // published while fillers occupy every table slot, so they live in the
    // overflow segments that the writers keep filling and emptying.
    std::vector<std::unique_ptr<PlainProcessor>> stable;
    std::vector<std::unique_ptr<PlainProcessor>> fillers;
    for (std::size_t i = 0; i < kStable; ++i) {
        if (i == kStable / 2) {
            while (detail::runtime_context_published_count_for_test() <
                   detail::kRuntimeContextSlots) {
                fillers.push_back(std::make_unique<PlainProcessor>());
                REQUIRE(fillers.back()->set_runtime_context(
                    context_for(WrapperFormat::none, Embedding::plugin, "filler")));
            }
        }
        stable.push_back(std::make_unique<PlainProcessor>());
        REQUIRE(stable.back()->set_runtime_context(
            context_for(WrapperFormat::clap, Embedding::plugin, "stable-" + std::to_string(i))));
    }
    fillers.clear();

    std::atomic<bool> stop{false};
    std::atomic<std::size_t> reader_mismatches{0};
    std::atomic<std::size_t> reads{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back([&] {
            std::size_t local = 0;
            while (!stop.load(std::memory_order_acquire)) {
                for (std::size_t i = 0; i < kStable; ++i) {
                    const auto& rt = stable[i]->runtime_context();
                    if (rt.host_reported_name != "stable-" + std::to_string(i))
                        reader_mismatches.fetch_add(1);
                    ++local;
                }
            }
            reads.fetch_add(local);
        });
    }

    std::atomic<std::size_t> writer_mismatches{0};
    std::atomic<std::size_t> crossed_rounds{0};
    // Writers meet at three barriers per round. Each wait has a deadline so a
    // wedged writer fails the test instead of hanging it.
    std::atomic<std::size_t> barrier_timeouts{0};
    auto wait_for_writers = [&](const std::atomic<int>& arrived, int target) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (arrived.load() < target && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        if (arrived.load() < target)
            barrier_timeouts.fetch_add(1);
    };
    std::atomic<int> published_writers{0};
    std::atomic<int> counted_writers{0};
    std::atomic<int> released_writers{0};
    std::vector<std::thread> writers;
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w] {
            for (int round = 0; round < kRounds; ++round) {
                std::vector<std::unique_ptr<PlainProcessor>> mine;
                mine.reserve(batch);
                for (std::size_t i = 0; i < batch; ++i) {
                    mine.push_back(std::make_unique<PlainProcessor>());
                    const auto name = std::to_string(w) + ":" + std::to_string(i);
                    if (!mine.back()->set_runtime_context(
                            context_for(WrapperFormat::vst3, Embedding::plugin, name)))
                        writer_mismatches.fetch_add(1);
                }
                // Every writer's batch is live at once here.
                published_writers.fetch_add(1);
                wait_for_writers(published_writers, (round + 1) * kWriters);
                if (w == 0 && detail::runtime_context_published_count_for_test() >
                                  detail::kRuntimeContextSlots)
                    crossed_rounds.fetch_add(1);
                // Nobody releases until the live count has been read.
                counted_writers.fetch_add(1);
                wait_for_writers(counted_writers, (round + 1) * kWriters);
                for (std::size_t i = 0; i < batch; ++i) {
                    if (mine[i]->runtime_context().host_reported_name !=
                        std::to_string(w) + ":" + std::to_string(i))
                        writer_mismatches.fetch_add(1);
                }
                mine.clear();
                released_writers.fetch_add(1);
                wait_for_writers(released_writers, (round + 1) * kWriters);
            }
        });
    }
    for (auto& t : writers)
        t.join();
    stop.store(true, std::memory_order_release);
    for (auto& t : readers)
        t.join();

    CHECK(barrier_timeouts == 0);
    CHECK(crossed_rounds == static_cast<std::size_t>(kRounds));
    CHECK(reads > 0);
    CHECK(reader_mismatches == 0);
    CHECK(writer_mismatches == 0);
    for (std::size_t i = 0; i < kStable; ++i)
        CHECK(stable[i]->runtime_context().host_reported_name == "stable-" + std::to_string(i));
}

TEST_CASE("The runtime context reads the same from another thread",
          "[format][runtime-context][rt-safety]") {
    PlainProcessor p;
    REQUIRE(p.set_runtime_context(context_for(WrapperFormat::au_v2, Embedding::plugin, "host")));
    const RuntimeContext* seen = nullptr;
    std::thread audio([&] { seen = &p.runtime_context(); });
    audio.join();
    CHECK(seen == &p.runtime_context());
    CHECK(seen->format == WrapperFormat::au_v2);
}

TEST_CASE("A destroyed processor's context does not reach a new one at the same address",
          "[format][runtime-context]") {
    alignas(PlainProcessor) std::byte storage[sizeof(PlainProcessor)];
    auto* first = new (storage) PlainProcessor;
    REQUIRE(first->set_runtime_context(context_for(WrapperFormat::clap, Embedding::plugin)));
    first->~PlainProcessor();
    CHECK(detail::find_runtime_context(storage) == nullptr);

    auto* replacement = new (storage) PlainProcessor;
    REQUIRE(static_cast<void*>(replacement) == static_cast<void*>(storage));
    CHECK_FALSE(replacement->has_runtime_context());
    CHECK(replacement->runtime_context().format == WrapperFormat::none);
    replacement->~PlainProcessor();
}

TEST_CASE("editor_host_kind is derived from the embedding",
          "[format][runtime-context][editor-host-kind]") {
    PlainProcessor standalone;
    REQUIRE(standalone.set_runtime_context(
        context_for(WrapperFormat::standalone, Embedding::standalone_app)));
    CHECK(standalone.editor_host_kind() == EditorHostKind::standalone);

    PlainProcessor plugin;
    REQUIRE(plugin.set_runtime_context(context_for(WrapperFormat::vst3, Embedding::plugin)));
    CHECK(plugin.editor_host_kind() == EditorHostKind::plugin);

    PlainProcessor offline;
    REQUIRE(offline.set_runtime_context(context_for(WrapperFormat::none, Embedding::offline_tool)));
    CHECK(offline.editor_host_kind() == EditorHostKind::plugin);
}

TEST_CASE("set_editor_host_kind stays compatible with existing callers",
          "[format][runtime-context][editor-host-kind]") {
    ScopedRewriteCounter rewrites;

    SECTION("marking a fresh processor standalone publishes a standalone-app context") {
        PlainProcessor p;
        p.set_editor_host_kind(EditorHostKind::standalone);
        CHECK(p.editor_host_kind() == EditorHostKind::standalone);
        CHECK(p.runtime_context().format == WrapperFormat::standalone);
        CHECK(p.runtime_context().embedding == Embedding::standalone_app);
        CHECK(p.runtime_context().host.type == HostType::Standalone);
        // Repeating the kind it already has changes nothing.
        p.set_editor_host_kind(EditorHostKind::standalone);
        CHECK(g_rewrites == 0);
    }

    SECTION("plugin on a fresh processor publishes nothing") {
        PlainProcessor p;
        p.set_editor_host_kind(EditorHostKind::plugin);
        CHECK_FALSE(p.has_runtime_context());
        CHECK(p.editor_host_kind() == EditorHostKind::plugin);
        CHECK(g_rewrites == 0);
    }

    SECTION("contradicting a published context is refused as a rewrite") {
        PlainProcessor p;
        REQUIRE(p.set_runtime_context(context_for(WrapperFormat::clap, Embedding::plugin)));
        p.set_editor_host_kind(EditorHostKind::standalone);
        CHECK(g_rewrites == 1);
        CHECK(p.editor_host_kind() == EditorHostKind::plugin);
        CHECK(p.runtime_context().format == WrapperFormat::clap);
    }
}

TEST_CASE("Process host detection runs once across many reads",
          "[format][runtime-context][host-detection]") {
    reset_host_detection_for_test();
    REQUIRE(host_detection_count_for_test() == 0);

    const HostInfo first = detect_host_info();
    std::vector<std::thread> readers;
    std::atomic<int> mismatches{0};
    for (int t = 0; t < 8; ++t) {
        readers.emplace_back([&] {
            for (int i = 0; i < 64; ++i) {
                const auto info = detect_host_info();
                if (info.type != first.type || info.version.major != first.version.major)
                    mismatches.fetch_add(1);
                (void)detected_host_identifier();
            }
        });
    }
    for (auto& r : readers)
        r.join();

    CHECK(mismatches == 0);
    CHECK(host_detection_count_for_test() == 1);

    // The seam really resets: the next read classifies again.
    reset_host_detection_for_test();
    (void)detect_host_info();
    CHECK(host_detection_count_for_test() == 1);
}

TEST_CASE("A standalone app context never consults the process",
          "[format][runtime-context][host-detection]") {
    reset_host_detection_for_test();
    const auto context = make_runtime_context(WrapperFormat::standalone, Embedding::standalone_app);
    CHECK(context.host.type == HostType::Standalone);
    CHECK(context.host.version.is_unknown());
    CHECK(context.host_reported_name.empty());
    CHECK(host_detection_count_for_test() == 0);
}

TEST_CASE("A host-reported name wins over process detection",
          "[format][runtime-context][host-detection]") {
    reset_host_detection_for_test();

    const auto reaper =
        make_runtime_context(WrapperFormat::clap, Embedding::plugin, "REAPER", "7.12/macOS-arm64");
    CHECK(reaper.host.type == HostType::Reaper);
    CHECK(reaper.host.version.major == 7);
    CHECK(reaper.host.version.minor == 12);
    CHECK(reaper.host_reported_name == "REAPER");
    CHECK(reaper.host_reported_version == "7.12/macOS-arm64");
    // A parseable reported version needs nothing from the process.
    CHECK(host_detection_count_for_test() == 0);

    const auto bitwig =
        make_runtime_context(WrapperFormat::vst3, Embedding::plugin, "Bitwig Studio");
    CHECK(bitwig.host.type == HostType::Bitwig);

    // An unrecognised name keeps the verbatim string and falls back to the
    // process classification.
    const auto unknown =
        make_runtime_context(WrapperFormat::vst3, Embedding::plugin, "SomeValidator");
    CHECK(unknown.host_reported_name == "SomeValidator");
    CHECK(unknown.host.type == detect_host_info().type);
}

TEST_CASE("The process name never classifies as the Pulp standalone",
          "[format][runtime-context][host-detection]") {
    CHECK(host_type_from_process_name("pulp-standalone") == HostType::Unknown);
    CHECK(host_type_from_process_name("/Applications/PulpGain.app/Contents/MacOS/PulpGain") ==
          HostType::Unknown);
    reset_host_detection_for_test();
    CHECK(detect_host_info().type != HostType::Standalone);
}

#ifdef __APPLE__
TEST_CASE("AU v3 host identity is resolved per instance, not cached",
          "[format][runtime-context][host-detection][auv3]") {
    ScopedEnv identifier("AU_HOST_IDENTIFIER", nullptr);
    reset_host_detection_for_test();
    {
        ScopedEnv bundle("AU_HOST_BUNDLE_ID", "com.apple.logic10");
        // Prime the process-wide cache while the first wrapper is visible.
        (void)detect_host_info();
        const auto first = make_runtime_context(WrapperFormat::au_v3, Embedding::plugin);
        CHECK(first.host.type == HostType::LogicPro);
        CHECK(first.host_reported_name == "com.apple.logic10");
    }
    {
        ScopedEnv bundle("AU_HOST_BUNDLE_ID", "com.cockos.reaper");
        const auto second = make_runtime_context(WrapperFormat::au_v3, Embedding::plugin);
        CHECK(second.host.type == HostType::Reaper);
        CHECK(second.host_reported_name == "com.cockos.reaper");
        // The process cache still holds the first answer: only AU v3 re-reads.
        CHECK(detect_host_info().type == HostType::LogicPro);
    }
    CHECK(host_detection_count_for_test() == 1);
    reset_host_detection_for_test();
}
#endif

TEST_CASE("HeadlessHost publishes an offline-tool context before define_parameters",
          "[format][runtime-context][offline]") {
    g_seen = {};
    HeadlessHost host(&make_recording_processor);
    REQUIRE(host.valid());
    CHECK(g_seen.had_context);
    CHECK(g_seen.format == WrapperFormat::none);
    CHECK(g_seen.embedding == Embedding::offline_tool);
}

TEST_CASE("Runtime context names are stable", "[format][runtime-context]") {
    CHECK(wrapper_format_name(WrapperFormat::vst3) == "vst3");
    CHECK(wrapper_format_name(WrapperFormat::au_v3) == "au_v3");
    CHECK(wrapper_format_name(WrapperFormat::webclap) == "webclap");
    CHECK(embedding_name(Embedding::offline_tool) == "offline_tool");
    CHECK(embedding_name(Embedding::standalone_app) == "standalone_app");
}

// The usage shown in docs/reference/runtime-environment.md, compiled here so
// the documented seam cannot drift from the API.
namespace {
class SamplerLike : public PlainProcessor {
  public:
    void prepare(const PrepareContext&) override {
        const auto& rt = runtime_context();
        preload_all_samples_ = rt.embedding == Embedding::offline_tool; // app policy
    }
    bool preload_all_samples_ = false;
};
std::unique_ptr<Processor> make_sampler_like() {
    return std::make_unique<SamplerLike>();
}
} // namespace

TEST_CASE("The documented prepare() example sees the offline embedding",
          "[format][runtime-context][offline]") {
    HeadlessHost host(&make_sampler_like);
    REQUIRE(host.valid());
    host.prepare(48000.0, 128);
    auto* sampler = dynamic_cast<SamplerLike*>(host.processor());
    REQUIRE(sampler != nullptr);
    CHECK(sampler->preload_all_samples_);
}

TEST_CASE("PULP_RUNTIME_CONTEXT_LOG records each resolved context", "[format][runtime-context]") {
    const auto path =
        std::filesystem::temp_directory_path() /
        ("pulp-runtime-context-log-" + std::to_string(std::random_device{}()) + ".txt");
    std::filesystem::remove(path);
    {
        ScopedEnv log("PULP_RUNTIME_CONTEXT_LOG", path.string().c_str());
        (void)make_runtime_context(WrapperFormat::clap, Embedding::plugin, "REAPER", "7.12");
    }
    // Unset again: nothing more is written.
    (void)make_runtime_context(WrapperFormat::vst3, Embedding::plugin, "REAPER");

    std::ifstream in(path);
    std::stringstream text;
    text << in.rdbuf();
    CHECK(text.str() == "format=clap embedding=plugin host.type=REAPER host.version=7.12.0 "
                        "host_reported_name=\"REAPER\" host_reported_version=\"7.12\"\n");
    std::filesystem::remove(path);
}

TEST_CASE("UTF-16 host names convert to UTF-8, lone surrogates to U+FFFD",
          "[format][runtime-context][vst3]") {
    const char16_t ascii[] = u"REAPER";
    CHECK(detail::utf16_to_utf8(ascii, 128) == "REAPER");
    const char16_t accented[] = u"Ableton Liv\u00e9";
    CHECK(detail::utf16_to_utf8(accented, 128) == "Ableton Liv\xc3\xa9");
    const char16_t pair[] = {u'A', 0xD83C, 0xDFB9, 0}; // U+1F3B9 keyboard
    CHECK(detail::utf16_to_utf8(pair, 128) == "A\xf0\x9f\x8e\xb9");
    const char16_t lone_high[] = {u'A', 0xD83C, u'B', 0};
    CHECK(detail::utf16_to_utf8(lone_high, 128) == "A\xef\xbf\xbd"
                                                   "B");
    const char16_t lone_low[] = {0xDFB9, u'C', 0};
    CHECK(detail::utf16_to_utf8(lone_low, 128) == "\xef\xbf\xbd"
                                                  "C");
    // A high surrogate in the last unit of the buffer has no partner.
    const char16_t truncated[] = {u'D', 0xD83C};
    CHECK(detail::utf16_to_utf8(truncated, 2) == "D\xef\xbf\xbd");
}
