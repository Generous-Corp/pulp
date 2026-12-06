// The editor views `pulp create --ui vellum` generates, expanded from their
// templates (integrations/pulp-vellum/tests/CMakeLists.txt) and driven through
// the editor's idle tick with a meter feed: the output bar moves with sound,
// asks for no repaint while the reading is unchanged, and clears on the final
// quiet reading.

#include "tpl_effect_view.hpp"
#include "tpl_instrument_view.hpp"

#include <catch2/catch_test_macros.hpp>
#include <pulp/format/editor_host.hpp>
#include <pulp/state/store.hpp>
#include <pulp/vellum/param_port_model.hpp>
#include <vellum/value/value_feed.hpp>
#include <vellum/view/view.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace {

class Context final : public pulp::format::EditorContext {
  public:
    explicit Context(pulp::format::ParamPort& params) : params_(params) {}
    pulp::format::ParamPort& params() override {
        return params_;
    }
    pulp::format::VisualPort* visuals() override {
        return nullptr;
    }
    bool request_resize(const pulp::format::EditorSize&) override {
        return false;
    }
    bool host_action(const pulp::format::HostActionRequest&) override {
        return false;
    }
    pulp::format::EditorHostKind host_kind() const override {
        return pulp::format::EditorHostKind::plugin;
    }

  private:
    pulp::format::ParamPort& params_;
};

// One stereo meter channel called "output", published by hand.
class MeterFeed final : public ::vellum::value::ValueFeed {
  public:
    void publish(float peak) {
        peak_ = peak;
        ++count_;
    }

    std::size_t channel_count() const noexcept override {
        return 1;
    }
    ::vellum::value::ChannelInfo channel(std::size_t) const noexcept override {
        return {"output", "", ::vellum::value::ChannelShape::meter, 0.0f};
    }
    bool read_scalar(std::size_t, float&) noexcept override {
        return false;
    }
    std::size_t read_meter(std::size_t index, std::span<float> rms,
                           std::span<float> peak) noexcept override {
        if (index != 0 || count_ == 0)
            return 0;
        for (std::size_t ch = 0; ch < 2; ++ch) {
            if (ch < rms.size())
                rms[ch] = peak_ * 0.7f;
            if (ch < peak.size())
                peak[ch] = peak_;
        }
        return 2;
    }
    std::size_t read_vector(std::size_t, std::span<float>) noexcept override {
        return 0;
    }
    std::size_t read_events(std::size_t,
                            std::span<::vellum::value::ChannelEvent>) noexcept override {
        return 0;
    }
    std::uint32_t publish_count(std::size_t index) const noexcept override {
        return index == 0 ? count_ : 0;
    }

  private:
    float peak_ = 0.0f;
    std::uint32_t count_ = 0;
};

struct Params {
    pulp::state::StateStore store;
    std::unique_ptr<pulp::format::StateStoreParamPort> port;
    std::unique_ptr<pulp::vellum::ParamPortModel> model;

    explicit Params(const char* name) {
        pulp::state::ParamInfo info;
        info.id = 1;
        info.name = name;
        info.range = {0.0f, 100.0f, 100.0f};
        store.add_parameter(info);
        port = std::make_unique<pulp::format::StateStoreParamPort>(store);
        model = std::make_unique<pulp::vellum::ParamPortModel>(*port);
    }
};

std::uint64_t repaint_requests() {
    return ::vellum::view::View::damage_request_count();
}

template <typename RootView> void check_meter_idle(const char* param) {
    Params params(param);
    Context context(*params.port);
    MeterFeed feed;
    pulp::vellum::EditorEnv env{context, *params.model, &feed};
    RootView view(env);
    auto& meter = view.output_meter();

    // Nothing published yet: idle draws nothing.
    auto before = repaint_requests();
    view.editor_idle();
    CHECK(meter.level() == 0.0f);
    CHECK(repaint_requests() == before);

    // Sound moves the bar and asks for a repaint.
    feed.publish(0.5f);
    before = repaint_requests();
    view.editor_idle();
    const float level = meter.level();
    CHECK(level > 0.0f);
    CHECK(repaint_requests() > before);

    // The same reading, and one too close to move the bar, stay clean.
    before = repaint_requests();
    view.editor_idle();
    feed.publish(0.5f * 1.0001f);
    view.editor_idle();
    CHECK(meter.level() == level);
    CHECK(repaint_requests() == before);

    // The final quiet reading clears the bar, once.
    feed.publish(0.0f);
    before = repaint_requests();
    view.editor_idle();
    CHECK(meter.level() == 0.0f);
    CHECK(repaint_requests() > before);
    before = repaint_requests();
    view.editor_idle();
    CHECK(repaint_requests() == before);
}

template <typename RootView> void check_no_visuals(const char* param) {
    // A host may open the editor without a visual feed.
    Params params(param);
    Context context(*params.port);
    pulp::vellum::EditorEnv env{context, *params.model};
    RootView view(env);
    const auto before = repaint_requests();
    view.editor_idle();
    CHECK(view.output_meter().level() == 0.0f);
    CHECK(repaint_requests() == before);
}

} // namespace

TEST_CASE("create effect --ui vellum: the output meter repaints only when it moves",
          "[create-template][pulp-vellum][editor]") {
    check_meter_idle<tpl_effect::Tpl_effectView>("Mix");
    check_no_visuals<tpl_effect::Tpl_effectView>("Mix");
}

TEST_CASE("create instrument --ui vellum: the output meter repaints only when it moves",
          "[create-template][pulp-vellum][editor]") {
    check_meter_idle<tpl_instrument::Tpl_instrumentView>("Gain");
    check_no_visuals<tpl_instrument::Tpl_instrumentView>("Gain");
}
