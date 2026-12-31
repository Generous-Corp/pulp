// The processor-state chunk: what Processor::serialize_plugin_state() returns
// has to survive a session save and reopen beside the SDK's controls chunk.
// These drive the data model the way the host does: enumerate, size, get, set.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <pulp/format/aax_entry.hpp>
#include <pulp/format/aax_runtime_testing.hpp>
#include <pulp/format/processor.hpp>

#include <AAX_Errors.h>
#include <AAX_IEffectParameters.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace pulp::format::aax;
using namespace pulp::format::aax::testing;

constexpr pulp::state::ParamID kGain = 1;
constexpr std::uint8_t kGuard = 0xA5;

/// What the test processors do, reset by every test through Hooks{}.
struct Hooks {
    bool reject = false;
    std::optional<float> write_gain_on_restore;
    std::function<void()> during_restore;
    int process_calls = 0;
};
Hooks hooks;

class StatefulGain : public pulp::format::Processor {
  public:
    std::string memo = "default";

    pulp::format::PluginDescriptor descriptor() const override {
        return {
            .name = "StatefulGain",
            .manufacturer = "Pulp",
            .bundle_id = "com.pulp.stateful-gain",
            .version = "1.0.0",
            .category = pulp::format::PluginCategory::Effect,
            .input_buses = {{"Main In", 2, false}},
            .output_buses = {{"Main Out", 2, false}},
        };
    }
    void define_parameters(pulp::state::StateStore& store) override {
        store.add_parameter(
            {.id = kGain, .name = "Gain", .unit = "dB", .range = {-24.0f, 24.0f, 0.0f, 0.1f}});
    }
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>& out, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {
        ++hooks.process_calls;
        for (std::size_t ch = 0; ch < out.num_channels(); ++ch)
            std::fill_n(out.channel(ch).data(), out.num_samples(), 0.25f);
    }
    std::vector<std::uint8_t> serialize_plugin_state() const override {
        return {memo.begin(), memo.end()};
    }
    bool deserialize_plugin_state(std::span<const std::uint8_t> bytes) override {
        const std::string incoming(bytes.begin(), bytes.end());
        // Rollback hands back the state the processor already holds.
        if (hooks.reject && incoming != memo)
            return false;
        memo = incoming;
        if (hooks.write_gain_on_restore)
            state().set_value(kGain, *hooks.write_gain_on_restore);
        if (hooks.during_restore)
            hooks.during_restore();
        return true;
    }
};

class StatelessGain final : public StatefulGain {
  public:
    std::vector<std::uint8_t> serialize_plugin_state() const override {
        return {};
    }
};

std::unique_ptr<pulp::format::Processor> make_stateful() {
    return std::make_unique<StatefulGain>();
}
std::unique_ptr<pulp::format::Processor> make_stateless() {
    return std::make_unique<StatelessGain>();
}

EntryConfig stateful(const char* product = "Stat") {
    return make_entry_config(&make_stateful, "PulP", product, "StNt");
}

struct Model {
    IACFUnknown* unknown = nullptr;
    AAX_IEffectParameters* params = nullptr;
    EditorHost* host = nullptr;
    std::string gain_id;
    std::vector<std::byte> block = std::vector<std::byte>(private_data_block_size());

    explicit Model(const EntryConfig& config = stateful()) {
        const auto built = build_plugin_definition(config.factory, config.codes);
        REQUIRE(built.ok);
        gain_id = built.definition.parameters.front().aax_id;
        unknown = create_effect_parameters(config);
        REQUIRE(unknown != nullptr);
        unknown->AddRef();
        params = effect_parameters(unknown);
        host = editor_host(unknown);
        REQUIRE(effect_init_for_test(unknown) == AAX_SUCCESS);
    }
    ~Model() {
        if (algorithm_processor(block.data()))
            remove();
        unknown->Release();
    }
    void instantiate() {
        REQUIRE(reset_private_data(unknown, block.data(), block.size()) == AAX_SUCCESS);
    }
    void remove() {
        REQUIRE(instance_init_for_test(block.data(),
                                       AAX_eComponentInstanceInitAction_RemovingInstance) == 0);
    }
    StatefulGain& processor() {
        auto* p = static_cast<StatefulGain*>(algorithm_processor(block.data()));
        REQUIRE(p != nullptr);
        return *p;
    }
    void set_gain(double normalized) {
        REQUIRE(params->SetParameterNormalizedValue(gain_id.c_str(), normalized) == AAX_SUCCESS);
    }
    double gain() {
        double value = -1.0;
        REQUIRE(params->GetParameterNormalizedValue(gain_id.c_str(), &value) == AAX_SUCCESS);
        return value;
    }
    int chunk_count() {
        int32_t count = 0;
        REQUIRE(params->GetNumberOfChunks(&count) == AAX_SUCCESS);
        return count;
    }
};

/// A host-side chunk buffer, with guard bytes past the reported size.
struct Chunk {
    AAX_CTypeID id = 0;
    std::vector<std::uint64_t> storage;
    std::size_t reported = 0;

    AAX_SPlugInChunk* get() {
        return reinterpret_cast<AAX_SPlugInChunk*>(storage.data());
    }
    std::vector<std::uint8_t> data() {
        const auto* begin = reinterpret_cast<const std::uint8_t*>(get()->fData);
        return {begin, begin + get()->fSize};
    }
    static Chunk allocate(AAX_CTypeID id, std::size_t size) {
        Chunk chunk;
        chunk.id = id;
        chunk.reported = size;
        chunk.storage.assign((sizeof(AAX_SPlugInChunk) + size + 256) / 8, 0xA5A5A5A5A5A5A5A5ull);
        chunk.get()->fChunkID = id;
        chunk.get()->fSize = static_cast<int32_t>(size);
        return chunk;
    }
    bool guard_intact() {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(get()->fData);
        const auto* end = reinterpret_cast<const std::uint8_t*>(storage.data() + storage.size());
        return std::all_of(bytes + reported, end, [](std::uint8_t b) { return b == kGuard; });
    }
};

AAX_CTypeID chunk_id(Model& model, int index) {
    AAX_CTypeID id = 0;
    REQUIRE(model.params->GetChunkIDFromIndex(index, &id) == AAX_SUCCESS);
    return id;
}

Chunk get_chunk(Model& model, AAX_CTypeID id) {
    uint32_t size = 0;
    REQUIRE(model.params->GetChunkSize(id, &size) == AAX_SUCCESS);
    auto chunk = Chunk::allocate(id, size);
    REQUIRE(model.params->GetChunk(id, chunk.get()) == AAX_SUCCESS);
    REQUIRE(chunk.get()->fSize == static_cast<int32_t>(size));
    REQUIRE(chunk.guard_intact());
    return chunk;
}

std::vector<Chunk> save(Model& model) {
    std::vector<Chunk> chunks;
    for (int i = 0, n = model.chunk_count(); i < n; ++i)
        chunks.push_back(get_chunk(model, chunk_id(model, i)));
    return chunks;
}

void load(Model& model, std::vector<Chunk>& chunks) {
    for (auto& chunk : chunks)
        REQUIRE(model.params->SetChunk(chunk.id, chunk.get()) == AAX_SUCCESS);
}

/// A session saved by a model whose processor holds `memo` at gain 0.75.
std::vector<Chunk> session(const std::string& memo) {
    Model source;
    source.instantiate();
    source.processor().memo = memo;
    source.set_gain(0.75);
    return save(source);
}

} // namespace

TEST_CASE("AAX session round trip restores processor state", "[aax][state]") {
    hooks = {};
    auto saved = session("sample=kick.wav");
    Model reopened;
    reopened.instantiate();
    load(reopened, saved);
    CHECK(reopened.processor().memo == "sample=kick.wav");
    CHECK(reopened.gain() == 0.75);
    CHECK(saved.size() == 2);
}

TEST_CASE("AAX state restored before the audio instance exists reaches it", "[aax][state]") {
    hooks = {};
    auto saved = session("early");
    Model reopened;
    load(reopened, saved);
    reopened.instantiate();
    CHECK(reopened.processor().memo == "early");
}

TEST_CASE("AAX save with no audio instance returns the restored state", "[aax][state]") {
    hooks = {};
    auto saved = session("kept");
    Model reopened;
    load(reopened, saved);
    auto again = save(reopened);
    REQUIRE(again.size() == 2);
    CHECK(again[1].data() == saved[1].data());
}

TEST_CASE("AAX removing the audio instance keeps its latest state", "[aax][state]") {
    hooks = {};
    auto saved = session("opened");
    Model model;
    model.instantiate();
    load(model, saved);
    model.processor().memo = "edited";
    model.remove();
    auto after = save(model);
    REQUIRE(after.size() == 2);
    model.instantiate();
    CHECK(model.processor().memo == "edited");

    Model reopened;
    reopened.instantiate();
    load(reopened, after);
    CHECK(reopened.processor().memo == "edited");
}

TEST_CASE("AAX session with only the controls chunk still loads", "[aax][state]") {
    hooks = {};
    auto saved = session("new");
    saved.pop_back();
    Model reopened;
    reopened.instantiate();
    load(reopened, saved);
    CHECK(reopened.gain() == 0.75);
    CHECK(reopened.processor().memo == "default");
}

TEST_CASE("AAX processor without state keeps the single controls chunk", "[aax][state]") {
    hooks = {};
    Model model(make_entry_config(&make_stateless, "PulP", "Stls", "SlNt"));
    CHECK(model.chunk_count() == 1);
    model.instantiate();
    CHECK(model.chunk_count() == 1);
    AAX_CTypeID id = 0;
    CHECK(model.params->GetChunkIDFromIndex(1, &id) == AAX_ERROR_INVALID_CHUNK_INDEX);
    model.host->editor_processor();
    CHECK(model.chunk_count() == 1);
    model.remove();
    CHECK(model.chunk_count() == 1);
}

TEST_CASE("AAX state that becomes empty is saved as empty", "[aax][state]") {
    hooks = {};
    Model model;
    model.instantiate();
    REQUIRE(model.chunk_count() == 2);
    model.processor().memo.clear();
    auto saved = save(model);
    REQUIRE(saved.size() == 2);
    Model reopened;
    reopened.instantiate();
    load(reopened, saved);
    CHECK(reopened.processor().memo.empty());
}

TEST_CASE("AAX malformed state chunks change nothing", "[aax][state]") {
    hooks = {};
    auto saved = session("incoming");
    Model other(stateful("Othr"));
    other.instantiate();
    other.processor().memo = "incoming";
    auto foreign = save(other);

    Model model;
    model.instantiate();
    model.processor().memo = "current";
    const auto id = saved[1].id;
    const auto size = saved[1].get()->fSize;
    const auto refused = [&](Chunk chunk) {
        CHECK(model.params->SetChunk(id, chunk.get()) == AAX_ERROR_MALFORMED_CHUNK);
        CHECK(model.processor().memo == "current");
    };
    for (const int32_t bad : {-1, 0, 4, 23, size - 1, size + 1, INT32_MAX}) {
        auto chunk = saved[1];
        chunk.get()->fSize = bad;
        refused(chunk);
    }
    for (int32_t offset = 0; offset < size; ++offset) { // magic through CRC
        auto chunk = saved[1];
        chunk.get()->fData[offset] ^= 0x01;
        refused(chunk);
    }
    auto versioned = saved[1];
    versioned.get()->fVersion = 2;
    refused(versioned);
    auto mislabelled = saved[1];
    mislabelled.get()->fChunkID = id + 1;
    refused(mislabelled);
    refused(foreign[1]);
    CHECK(model.params->SetChunk(id, nullptr) == AAX_ERROR_NULL_ARGUMENT);
    CHECK(save(model)[1].data() != saved[1].data());
}

TEST_CASE("AAX chunk size holds when state grows before GetChunk", "[aax][state]") {
    hooks = {};
    Model model;
    model.instantiate();
    model.processor().memo = "short";
    const auto id = chunk_id(model, 1);
    uint32_t size = 0;
    REQUIRE(model.params->GetChunkSize(id, &size) == AAX_SUCCESS);
    model.processor().memo = std::string(4096, 'x');
    auto chunk = Chunk::allocate(id, size);
    REQUIRE(model.params->GetChunk(id, chunk.get()) == AAX_SUCCESS);
    CHECK(chunk.get()->fSize == static_cast<int32_t>(size));
    CHECK(chunk.guard_intact());
    Model reopened;
    reopened.instantiate();
    REQUIRE(reopened.params->SetChunk(id, chunk.get()) == AAX_SUCCESS);
    CHECK(reopened.processor().memo == "short");
}

TEST_CASE("AAX processor rejecting a state leaves everything as it was", "[aax][state]") {
    hooks = {};
    auto saved = session("incoming");
    Model model;
    model.instantiate();
    model.processor().memo = "current";
    model.set_gain(0.25);
    hooks.reject = true;
    CHECK(model.params->SetChunk(saved[1].id, saved[1].get()) == AAX_ERROR_MALFORMED_CHUNK);
    CHECK(model.processor().memo == "current");
    CHECK(model.gain() == 0.25);
}

TEST_CASE("AAX state a new processor rejects is still saved", "[aax][state]") {
    hooks = {};
    auto saved = session("from-newer-version");
    Model model;
    load(model, saved);
    hooks.reject = true;
    model.instantiate();
    CHECK(model.processor().memo == "default");
    CHECK(save(model)[1].data() == saved[1].data());
    model.remove();
    CHECK(save(model)[1].data() == saved[1].data());
}

TEST_CASE("AAX edits made after a rejected state are saved", "[aax][state]") {
    hooks = {};
    auto saved = session("from-newer-version");
    Model model;
    load(model, saved);
    hooks.reject = true;
    model.instantiate();
    model.processor().memo = "edited";
    auto live = save(model);
    model.remove();
    auto after_removal = save(model);
    hooks = {};
    for (auto* chunks : {&live, &after_removal}) {
        Model reopened;
        reopened.instantiate();
        load(reopened, *chunks);
        CHECK(reopened.processor().memo == "edited");
    }
}

TEST_CASE("AAX parameters come from the controls chunk in either order", "[aax][state]") {
    hooks = {};
    auto saved = session("with-params");
    for (const bool state_first : {false, true}) {
        hooks = {};
        auto chunks = saved;
        if (state_first)
            std::swap(chunks[0], chunks[1]);
        Model model;
        model.instantiate();
        auto* store = model.host->editor_store(); // the mirror is listening
        REQUIRE(store == algorithm_store(model.block.data()));
        hooks.write_gain_on_restore = -12.0f;
        load(model, chunks);
        store->pump_listeners();
        CHECK(model.gain() == 0.75);
        // No automation delegate here, so deliver the host's echo of the
        // controls chunk that a real session would send.
        REQUIRE(model.params->UpdateParameterNormalizedValue(
                    model.gain_id.c_str(), model.gain(), AAX_eUpdateSource_Chunk) == AAX_SUCCESS);
        CHECK(store->get_value(kGain) == Catch::Approx(12.0f));
    }
}

TEST_CASE("AAX fallback editor processor receives the restored state", "[aax][state]") {
    hooks = {};
    auto saved = session("for-editor");
    const auto memo_of = [](Model& model) {
        return static_cast<StatefulGain*>(model.host->editor_processor())->memo;
    };

    Model opened_first;
    CHECK(memo_of(opened_first) == "default");
    load(opened_first, saved);
    CHECK(memo_of(opened_first) == "for-editor");
    opened_first.instantiate();
    CHECK(opened_first.processor().memo == "for-editor");
    auto second = session("second");
    load(opened_first, second);
    CHECK(opened_first.processor().memo == "second");
    CHECK(memo_of(opened_first) == "second");

    Model opened_later;
    load(opened_later, saved);
    CHECK(memo_of(opened_later) == "for-editor");
}

TEST_CASE("AAX render skips the processor while its state is restored", "[aax][state]") {
    hooks = {};
    auto saved = session("live");
    Model model;
    model.instantiate();
    std::vector<float> left(64, 1.0f), right(64, 1.0f), out_l(64), out_r(64);
    float* inputs[2] = {left.data(), right.data()};
    float* outputs[2] = {out_l.data(), out_r.data()};
    bool rendered = false;
    hooks.during_restore = [&] {
        rendered = render_for_test(model.block.data(), inputs, outputs, 64, 48000.0);
    };
    load(model, saved);
    REQUIRE(rendered);
    CHECK(hooks.process_calls == 0);
    CHECK(out_l[63] == 1.0f); // passed through
    REQUIRE(render_for_test(model.block.data(), inputs, outputs, 64, 48000.0));
    CHECK(hooks.process_calls == 1);
    CHECK(out_l[63] == 0.25f);
}

TEST_CASE("AAX compare and change count follow processor state", "[aax][state]") {
    hooks = {};
    auto saved = session("reference");
    Model model;
    model.instantiate();
    int32_t before = 0, after = 0;
    REQUIRE(model.params->GetNumberOfChanges(&before) == AAX_SUCCESS);
    load(model, saved);
    REQUIRE(model.params->GetNumberOfChanges(&after) == AAX_SUCCESS);
    CHECK(after > before);
    const auto equal = [&](Chunk chunk) {
        AAX_CBoolean is_equal = false;
        REQUIRE(model.params->CompareActiveChunk(chunk.get(), &is_equal) == AAX_SUCCESS);
        return is_equal != 0;
    };
    CHECK(equal(saved[1]));
    model.processor().memo = "changed";
    CHECK_FALSE(equal(saved[1]));
    auto damaged = saved[1];
    damaged.get()->fData[0] ^= 0x01;
    CHECK(equal(damaged));
}
