#include <catch2/catch_test_macros.hpp>

#include <pulp/audio/buffer.hpp>
#include <pulp/audio/synthetic_external_source.hpp>

#include <vector>

using pulp::audio::Buffer;
using pulp::audio::ExternalSourceBlockMetadata;
using pulp::audio::ExternalSourceErrorCode;
using pulp::audio::ExternalSourceKind;
using pulp::audio::ExternalSourceOpenOptions;
using pulp::audio::ExternalSourceSelector;
using pulp::audio::ExternalSourceState;
using pulp::audio::SyntheticExternalSourceProvider;

TEST_CASE("synthetic external source exposes a portable descriptor and lifecycle",
          "[audio][external-source]") {
    SyntheticExternalSourceProvider provider;
    const auto descriptors = provider.enumerate();
    REQUIRE(descriptors.size() == 1);
    REQUIRE(descriptors.front().kind == ExternalSourceKind::virtual_device);
    REQUIRE(descriptors.front().persistent_id == "synthetic-source");

    auto opened = provider.open(ExternalSourceSelector{}, ExternalSourceOpenOptions{});
    REQUIRE(opened.has_value());
    auto session = std::move(opened.value());
    REQUIRE(session->status().state == ExternalSourceState::ready);

    std::vector<ExternalSourceState> events;
    session->set_event_callback([&](const auto& status) { events.push_back(status.state); });
    REQUIRE(session->start().has_value());
    REQUIRE(session->status().state == ExternalSourceState::running);
    session->stop();
    REQUIRE(session->status().state == ExternalSourceState::stopped);
    REQUIRE(events == std::vector<ExternalSourceState>{ExternalSourceState::running,
                                                       ExternalSourceState::stopped});
}

TEST_CASE("synthetic external source delivers bounded deterministic blocks",
          "[audio][external-source]") {
    SyntheticExternalSourceProvider provider;
    auto opened = provider.open(ExternalSourceSelector{}, ExternalSourceOpenOptions{
                                                              .requested_sample_rate = 48000.0,
                                                              .requested_channels = 2,
                                                              .max_block_frames = 32,
                                                              .ring_capacity_frames = 128,
                                                          });
    REQUIRE(opened.has_value());
    auto session = std::move(opened.value());
    REQUIRE(session->start().has_value());

    Buffer<float> buffer(2, 64);
    ExternalSourceBlockMetadata metadata;
    const auto result = session->reader().pull(buffer.view(), metadata);
    REQUIRE(result.requested_frames == 64);
    REQUIRE(result.frames == 32);
    REQUIRE(metadata.source_frame == 0);
    REQUIRE(buffer.channel(0)[0] == 0.0f);
    REQUIRE(buffer.channel(0)[31] > 0.0f);
    REQUIRE(buffer.channel(0)[32] == 0.0f);
    REQUIRE(session->reader().stats().delivered_frames == 32);
    REQUIRE((metadata.flags & static_cast<std::uint32_t>(
                                  pulp::audio::ExternalSourceBlockFlag::underrun_filled)) != 0);
    REQUIRE(session->reader().stats().underrun_frames == 32);
}

TEST_CASE("synthetic external source rejects unmatched selectors and invalid options",
          "[audio][external-source]") {
    SyntheticExternalSourceProvider provider;
    auto missing = provider.open(ExternalSourceSelector{.id = std::string("missing")},
                                 ExternalSourceOpenOptions{});
    REQUIRE_FALSE(missing.has_value());
    REQUIRE(missing.error().code == ExternalSourceErrorCode::invalid_selector);

    auto application =
        provider.open(ExternalSourceSelector{.application_id = std::string("com.example.player")},
                      ExternalSourceOpenOptions{});
    REQUIRE_FALSE(application.has_value());
    REQUIRE(application.error().code == ExternalSourceErrorCode::invalid_selector);

    auto invalid = provider.open(ExternalSourceSelector{},
                                 ExternalSourceOpenOptions{.requested_sample_rate = 0.0});
    REQUIRE_FALSE(invalid.has_value());
    REQUIRE(invalid.error().code == ExternalSourceErrorCode::invalid_configuration);
}
