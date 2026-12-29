#pragma once

/// JSON evidence for the offline aliasing and modulation-sideband analyzers.
///
/// These serializers keep the analyzer's measured scalar fields and add the
/// shared availability envelope used by `pulp audio validate doctor` and the
/// `pulp_audio_validate` MCP operation. They never invent values for a refused
/// or unresolved measurement.

#include "audio_spectrum.hpp"

#include <string>
#include <string_view>

namespace pulp::test::audio {

/// Serialize a completed alias report. `exit_code` is normally 0 or 1. Pass
/// `available=false` with a reason when the input could not be measured and
/// all numeric readings must be omitted.
std::string alias_report_to_json(const AliasReport& report,
                                 std::string_view scenario,
                                 int exit_code = 0,
                                 bool available = true,
                                 std::string_view reason = {});

/// Serialize a completed modulation-sideband report with the same envelope as
/// `alias_report_to_json`.
std::string sideband_report_to_json(const ModulationSidebandReport& report,
                                    std::string_view scenario,
                                    int exit_code = 0,
                                    bool available = true,
                                    std::string_view reason = {});

} // namespace pulp::test::audio
