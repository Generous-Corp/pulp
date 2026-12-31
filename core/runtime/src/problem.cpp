#include <pulp/runtime/problem.hpp>

#include <array>

namespace pulp::runtime {
namespace {

constexpr std::array<ProblemCode, 8> kProblemCodes{{
    {"broker-unavailable", "The local control broker is unavailable.", true,
     "Run `pulp doctor --only \"Control broker\"`, then retry against the same instance ID."},
    {"instance-not-found", "The exact broker-issued instance was not found.", false,
     "Refresh `pulp control instances --json` and use the intended live instance ID."},
    {"permission-denied", "The requested operation is not permitted for this grant.", false,
     "Request the narrowest grant that declares this operation, or keep the operation read-only."},
    {"unknown-needs-refresh", "The request outcome is unknown after its deadline.", true,
     "Refresh the exact instance state and receipt before deciding whether to retry."},
    {"no-such-file", "The requested input file does not exist.", false,
     "Check the path and provide an existing readable file."},
    {"unreadable-audio", "The input exists but is not readable audio.", false,
     "Provide a supported audio file and verify its permissions."},
    {"invalid-artifact", "The artifact does not contain a valid Pulp control manifest.", false,
     "Rebuild the artifact with an explicit supported control profile, then run the audit again."},
    {"invalid-argument", "One or more arguments do not satisfy the command contract.", false,
     "Read the command help and provide values that match the declared argument types."},
}};

} // namespace

bool is_registered_problem_code(std::string_view code) noexcept {
    return lookup_problem_code(code).has_value();
}

std::optional<ProblemCode> lookup_problem_code(std::string_view code) noexcept {
    for (const auto& entry : kProblemCodes) {
        if (entry.code == code)
            return entry;
    }
    return std::nullopt;
}

} // namespace pulp::runtime
