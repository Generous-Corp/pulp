#pragma once

// One set of checks for how a format adapter saves and restores plug-in-owned
// state when something goes wrong, run against each adapter through its own
// host-facing calls. See plugin_state_io::StateKeeper.

#include <pulp/format/processor.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace pulp::test {

class StateKeeperProcessor : public format::Processor {
  public:
    static constexpr state::ParamID kAmount = 1;
    static inline StateKeeperProcessor* last = nullptr;
    static inline format::PluginCategory category = format::PluginCategory::Effect;

    StateKeeperProcessor() {
        last = this;
    }

    format::PluginDescriptor descriptor() const override {
        format::PluginDescriptor d;
        d.name = "State Keeper Test";
        d.manufacturer = "PulpTest";
        d.bundle_id = "com.pulp.test.state-keeper";
        d.version = "1.0.0";
        d.category = category;
        if (category == format::PluginCategory::Effect)
            d.input_buses = {{"Audio In", 2}};
        d.output_buses = {{"Audio Out", 2}};
        d.accepts_midi = category != format::PluginCategory::Effect;
        d.produces_midi = category == format::PluginCategory::MidiEffect;
        return d;
    }
    void define_parameters(state::StateStore& store) override {
        store.add_parameter({.id = kAmount, .name = "Amount", .range = {0.0f, 10.0f, 1.0f}});
    }
    void prepare(const format::PrepareContext&) override {}
    void process(audio::BufferView<float>& out, const audio::BufferView<const float>&,
                 midi::MidiBuffer&, midi::MidiBuffer&, const format::ProcessContext&) override {
        out.clear();
    }

    std::vector<uint8_t> serialize_plugin_state() const override {
        ++saves;
        ++serialize_calls;
        if (fail_to_save)
            throw std::runtime_error("cannot save");
        if (throw_after_serialize > 0 && serialize_calls > throw_after_serialize)
            throw std::runtime_error("cannot save");
        return {work.begin(), work.end()};
    }
    bool deserialize_plugin_state(std::span<const uint8_t> bytes) override {
        if (during_load)
            during_load();
        const std::string incoming(bytes.begin(), bytes.end());
        if (!refused.empty() && incoming == refused)
            return false;
        work = incoming;
        return true;
    }

    float amount() const {
        return state().get_value(kAmount);
    }
    void set_amount(float value) {
        state().set_value(kAmount, value);
    }

    std::string work;    ///< the plug-in's own data
    std::string refused; ///< a payload it cannot read
    bool fail_to_save = false;
    mutable int saves = 0;
    mutable int serialize_calls = 0;
    int throw_after_serialize = 0;
    std::function<void()> during_load;
};

inline std::unique_ptr<format::Processor> create_state_keeper_processor() {
    return std::make_unique<StateKeeperProcessor>();
}

/// @p make returns a unique_ptr to a new instance with `processor`, `save()`,
/// which returns Pulp's bytes from the saved state, `load(bytes)`, `play()`,
/// which renders one block, and `tell_host()`, which lets the adapter deliver
/// what the processor reported.
template <typename Make> void check_state_keeper(Make make) {
    using Bytes = std::vector<uint8_t>;
    const auto saved_state = [&](const char* work, float amount) {
        auto host = make();
        host->processor->work = work;
        host->processor->set_amount(amount);
        return host->save();
    };
    // What a later session finds in `bytes`.
    struct Found {
        std::string work;
        float amount = 0;
        bool operator==(const Found&) const = default;
    };
    const auto reopen = [&](const Bytes& bytes) {
        auto host = make();
        host->load(bytes);
        return Found{host->processor->work, host->processor->amount()};
    };
    const Bytes song = saved_state("song", 3.0f);
    REQUIRE((reopen(song) == Found{"song", 3.0f}));

    SECTION("a new instance is not asked to save itself") {
        CHECK(make()->processor->saves == 0);
    }
    SECTION("a failed save writes the last saved data and the current parameters") {
        auto host = make();
        host->processor->work = "mine";
        host->save();
        host->processor->set_amount(5.0f);
        host->processor->fail_to_save = true;
        CHECK((reopen(host->save()) == Found{"mine", 5.0f}));
        host->processor->fail_to_save = false;
        host->processor->work = "newer";
        CHECK((reopen(host->save()) == Found{"newer", 5.0f}));
    }
    SECTION("a failed save after opening a song keeps the song's data") {
        auto host = make();
        host->load(song);
        host->processor->fail_to_save = true;
        CHECK((reopen(host->save()) == Found{"song", 3.0f}));
    }
    SECTION("a failed save does not bring back data an empty state replaced") {
        const Bytes empty = saved_state("", 2.0f);
        auto host = make();
        host->processor->work = "old";
        host->save();
        host->load(empty);
        REQUIRE(host->processor->work.empty());
        host->processor->fail_to_save = true;
        CHECK((reopen(host->save()) == Found{"", 2.0f}));
    }
    SECTION("a failed save with nothing earlier still writes the parameters") {
        auto host = make();
        host->processor->set_amount(4.0f);
        host->processor->fail_to_save = true;
        CHECK((reopen(host->save()) == Found{"", 4.0f}));
    }

    SECTION("a new instance gives a state it refused back unchanged") {
        auto host = make();
        host->processor->refused = "song";
        host->load(song);
        REQUIRE(host->processor->work.empty());
        CHECK(host->save() == song);
        host->play();
        CHECK(host->save() == song);

        SECTION("until a parameter changes") {
            host->processor->set_amount(6.0f);
            CHECK((reopen(host->save()) == Found{"", 6.0f}));
        }
        SECTION("until its own data changes, reported or not") {
            host->processor->work = "mine";
            CHECK((reopen(host->save()).work == "mine"));
            // Given up for good.
            host->processor->work.clear();
            CHECK(host->save() != song);
        }
        SECTION("until another state loads") {
            host->load(saved_state("other", 7.0f));
            CHECK((reopen(host->save()) == Found{"other", 7.0f}));
        }
    }
    SECTION("a state is kept while the plug-in cannot save itself") {
        auto host = make();
        host->processor->refused = "song";
        SECTION("from the start") {
            host->processor->fail_to_save = true;
            host->load(song);
            CHECK(host->save() == song);
            // What it holds was never known, so it wins once it can be saved.
            host->processor->work = "mine";
            host->processor->fail_to_save = false;
            CHECK((reopen(host->save()).work == "mine"));
        }
        SECTION("for one save") {
            host->load(song);
            host->processor->fail_to_save = true;
            CHECK(host->save() == song);
            host->processor->fail_to_save = false;
            CHECK(host->save() == song);
        }
        SECTION("unless a parameter changed") {
            host->load(song);
            host->processor->fail_to_save = true;
            host->processor->set_amount(6.0f);
            CHECK((reopen(host->save()) == Found{"", 6.0f}));
        }
    }
    SECTION("a change the host was already told of still counts") {
        auto host = make();
        host->processor->work = "mine";
        host->processor->flag_state_dirty();
        host->tell_host();
        REQUIRE_FALSE(host->processor->state_dirty_pending());
        host->processor->refused = "song";
        host->load(song);
        CHECK((reopen(host->save()).work == "mine"));
    }
    SECTION("a dirty report delivered during restoration keeps the refused state") {
        auto host = make();
        host->processor->refused = "song";
        SECTION("first load") {}
        SECTION("another refused load") {
            host->load(song);
        }
        host->processor->during_load = [&] {
            host->processor->flag_state_dirty();
            host->tell_host();
        };
        host->load(song);
        CHECK(host->save() == song);
    }
    SECTION("a dirty report after a refusal drops the refused state") {
        auto host = make();
        host->processor->refused = "song";
        host->load(song);
        SECTION("unchanged empty payload") {}
        SECTION("payload unavailable") {
            host->processor->fail_to_save = true;
        }
        host->processor->flag_state_dirty();
        host->tell_host();
        REQUIRE_FALSE(host->processor->state_dirty_pending());
        CHECK((reopen(host->save()).work.empty()));
    }
    SECTION("a report raised by a refused load, and not delivered before it ends") {
        auto host = make();
        auto* processor = host->processor;
        processor->refused = "song";
        processor->during_load = [=] { processor->flag_state_dirty(); };
        for (int loads = GENERATE(1, 2); loads > 0; --loads)
            host->load(song);
        REQUIRE(processor->state_dirty_pending());
        const bool edited = GENERATE(false, true);
        processor->fail_to_save = GENERATE(false, true);
        if (edited)
            processor->flag_state_dirty();
        if (GENERATE(false, true)) // the host is told before it saves
            host->tell_host();
        CHECK((host->save() == song) != edited);
    }
    SECTION("a new instance gives a damaged state back unchanged") {
        Bytes damaged = song;
        damaged.back() ^= 0x5a;
        auto host = make();
        host->load(damaged);
        REQUIRE(host->processor->work.empty());
        CHECK(host->save() == damaged);
    }
    SECTION("a refused state never replaces work in progress") {
        auto host = make();
        host->play();
        // Not reported with flag_state_dirty(), and every parameter at default.
        host->processor->work = "mine";
        host->processor->refused = "song";
        host->load(song);
        CHECK((reopen(host->save()) == Found{"mine", 1.0f}));
    }
    SECTION("a refused state never replaces an opened song") {
        auto host = make();
        host->load(saved_state("other", 7.0f));
        host->processor->refused = "song";
        host->load(song);
        CHECK((reopen(host->save()) == Found{"other", 7.0f}));
    }
    SECTION("a refused state does not clear data the plug-in cannot save") {
        auto host = make();
        host->processor->work = "mine";
        host->processor->fail_to_save = true;
        host->processor->refused = "song";
        host->load(song);
        CHECK(host->processor->work == "mine");
    }
}

} // namespace pulp::test
