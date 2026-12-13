#pragma once

#include <memory>

#include <pulp/audio/external_source.hpp>

namespace pulp::audio {

/// Deterministic provider used by cross-platform contract tests and examples.
/// It emits a bounded ramp and has no OS or third-party dependency.
class SyntheticExternalSourceProvider final : public ExternalSourceProvider {
public:
    explicit SyntheticExternalSourceProvider(std::string provider_id = "synthetic");
    ~SyntheticExternalSourceProvider() override;

    std::string_view provider_id() const noexcept override;
    std::vector<ExternalSourceDescriptor> enumerate() override;
    runtime::Result<std::unique_ptr<ExternalSourceSession>, ExternalSourceError> open(
        const ExternalSourceSelector& selector,
        const ExternalSourceOpenOptions& options) override;

private:
    std::string provider_id_;
};

}  // namespace pulp::audio
