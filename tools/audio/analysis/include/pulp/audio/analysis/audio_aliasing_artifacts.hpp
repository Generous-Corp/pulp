#pragma once

/// JSON evidence for aliasing and modulation-sideband analyzers.

#include <string>
#include <string_view>

namespace pulp::test::audio {

struct AliasReport;
struct ModulationSidebandReport;

/// Serialize a completed alias report, omitting unavailable numeric readings.
std::string alias_report_to_json(const AliasReport& report, std::string_view scenario,
                                 int exit_code = 0, bool available = true,
                                 std::string_view reason = {});

/// Serialize a completed modulation-sideband report with the same envelope.
std::string sideband_report_to_json(const ModulationSidebandReport& report,
                                    std::string_view scenario, int exit_code = 0,
                                    bool available = true, std::string_view reason = {});

} // namespace pulp::test::audio
