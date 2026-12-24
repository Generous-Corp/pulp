#pragma once

#include <algorithm>
#include <array>
#include <string>
#include <string_view>

namespace pulp::cli::control {

/// Control operations a Standalone cannot serve while its editor comes from
/// Vellum (PULP_UI_FROM_VELLUM_IN_TREE). Tracked in kVellumControlIssue.
inline constexpr std::array<std::string_view, 7> kVellumControlGaps = {
    "dev.pulp.ui/capture@1",      "dev.pulp.ui/input@1",         "dev.pulp.ui/observe@1",
    "dev.pulp.logs/read@1",       "dev.pulp.runtime/evaluate@1", "dev.pulp.trace/control@1",
    "dev.pulp.gpu/health.read@1",
};
inline constexpr std::string_view kVellumControlIssue =
    "https://github.com/Generous-Corp/pulp/issues/13175";

/// `explanation`, plus the likely reason and the way back when this `pulp` was
/// built with its UI from Vellum and the target reported that `operation` is
/// not built. Any other refusal (consent, policy, connection) is returned
/// unchanged. The target may come from another SDK, so the text says "may".
inline std::string explain_refusal(bool ui_from_vellum, std::string_view operation,
                                   std::string_view code, std::string explanation) {
    if (!ui_from_vellum || (code != "capability-unavailable" && code != "not_built") ||
        std::ranges::find(kVellumControlGaps, operation) == kVellumControlGaps.end())
        return explanation;
    if (!explanation.empty())
        explanation += ". ";
    explanation += "The target may come from Vellum mode, which does not serve ";
    explanation += operation;
    explanation += " yet (";
    explanation += kVellumControlIssue;
    // No plug-in can declare GPU health, so rebuilding one would not help.
    if (operation == "dev.pulp.gpu/health.read@1")
        explanation += "). Only the control host installed with an SDK that has Pulp's own UI "
                       "serves it; a plug-in never does";
    else
        explanation += "). To use it, build the plug-in with Pulp's own UI: "
                       "-DPULP_UI_FROM_VELLUM_IN_TREE=OFF";
    return explanation;
}

} // namespace pulp::cli::control
