#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pulp::bench {

struct Pair {
    double a = 0;
    double b = 0;
};
struct Interval {
    double lower = 0;
    double upper = 0;
};
struct Estimate {
    std::size_t n = 0;
    double a_median = 0;
    double b_median = 0;
    double ratio = 1;
    Interval ci;
    double p = 1;
};

// Offline only. Resamples complete pairs, never blocks or independent sides.
// Percentile CI of the median; fixed PRNG and index mapping for replay.
std::optional<Estimate> paired_bootstrap(std::span<const Pair>, std::uint64_t seed,
                                         bool lower_is_better = true);
std::optional<Interval> delta_bootstrap(std::span<const Pair>, std::uint64_t seed);
std::vector<double> holm_adjust(std::span<const double> p_values);
std::string verdict(const Estimate&, double holm_p, double margin);

struct EventEstimate {
    std::size_t n = 0;
    std::size_t a_events = 0;
    std::size_t b_events = 0;
    std::size_t a_only = 0;
    std::size_t b_only = 0;
    double p = 1;
};
// Exact two-sided McNemar test: each pair contains binary run indicators.
// Pairing is preserved, and event counts within a run never increase n.
std::optional<EventEstimate> exact_events(std::span<const Pair>);

} // namespace pulp::bench
