#include <pulp/bench/statistics.hpp>

#include <algorithm>
#include <cmath>
#include <numeric>
#include <random>

namespace pulp::bench {
namespace {
constexpr std::size_t kResamples = 10'000;

double median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    const auto n = values.size();
    return n % 2 ? values[n / 2] : values[n / 2 - 1] / 2 + values[n / 2] / 2;
}

// std::uniform_int_distribution does not specify the mapping across libraries.
std::size_t index(std::mt19937_64& rng, std::size_t n) {
    const auto bound = static_cast<std::uint64_t>(n);
    const auto threshold = (std::uint64_t{0} - bound) % bound;
    std::uint64_t value;
    do {
        value = rng();
    } while (value < threshold);
    return static_cast<std::size_t>(value % bound);
}

Interval bootstrap(const std::vector<double>& values, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::vector<double> draws(kResamples), sample(values.size());
    for (auto& draw : draws) {
        for (auto& value : sample)
            value = values[index(rng, values.size())];
        draw = median(sample);
    }
    std::sort(draws.begin(), draws.end());
    // Conservative order statistics bracketing 2.5 and 97.5 percent.
    return {draws[249], draws[9750]};
}

double binomial_two_sided(std::size_t left, std::size_t right) {
    const auto n = left + right;
    if (n == 0)
        return 1;
    const auto k = std::min(left, right);
    // Evaluate near the tail's largest term, avoiding underflow of 2^-n.
    const long double log_pk = std::lgamma(static_cast<long double>(n) + 1) -
                               std::lgamma(static_cast<long double>(k) + 1) -
                               std::lgamma(static_cast<long double>(n - k) + 1) -
                               static_cast<long double>(n) * std::log(2.0L);
    long double term = 1, sum = 1;
    for (std::size_t i = k; i > 0; --i) {
        term *= static_cast<long double>(i) / static_cast<long double>(n - i + 1);
        sum += term;
    }
    return static_cast<double>(std::min(1.0L, 2 * std::exp(log_pk) * sum));
}
} // namespace

std::optional<Estimate> paired_bootstrap(std::span<const Pair> pairs, std::uint64_t seed,
                                         bool lower_is_better) {
    if (pairs.empty() || pairs.size() > 10'000)
        return std::nullopt;
    std::vector<double> a, b, ratios;
    std::size_t less = 0, greater = 0;
    for (auto pair : pairs) {
        if (!std::isfinite(pair.a) || !std::isfinite(pair.b) || pair.a < 0 || pair.b < 0)
            return std::nullopt;
        // Zero/zero is an observed equality; a one-sided zero has no finite ratio.
        if ((pair.a == 0) != (pair.b == 0))
            return std::nullopt;
        const auto ratio = pair.a == 0 ? 1 : (lower_is_better ? pair.b / pair.a : pair.a / pair.b);
        if (!std::isfinite(ratio) || ratio <= 0)
            return std::nullopt;
        a.push_back(pair.a);
        b.push_back(pair.b);
        ratios.push_back(ratio);
        less += ratio < 1;
        greater += ratio > 1;
    }
    return Estimate{pairs.size(),
                    median(a),
                    median(b),
                    median(ratios),
                    bootstrap(ratios, seed),
                    binomial_two_sided(less, greater)};
}

std::optional<Interval> delta_bootstrap(std::span<const Pair> pairs, std::uint64_t seed) {
    if (pairs.empty() || pairs.size() > 10'000)
        return std::nullopt;
    std::vector<double> deltas;
    for (auto pair : pairs) {
        const double delta = pair.b - pair.a;
        if (!std::isfinite(pair.a) || !std::isfinite(pair.b) || !std::isfinite(delta))
            return std::nullopt;
        deltas.push_back(delta);
    }
    return bootstrap(deltas, seed);
}

std::vector<double> holm_adjust(std::span<const double> values) {
    std::vector<std::size_t> order(values.size());
    std::iota(order.begin(), order.end(), 0);
    const auto valid = [](double p) { return std::isfinite(p) && p >= 0 && p <= 1 ? p : 1.0; };
    std::stable_sort(order.begin(), order.end(),
                     [&](auto a, auto b) { return valid(values[a]) < valid(values[b]); });
    std::vector<double> adjusted(values.size());
    double previous = 0;
    for (std::size_t i = 0; i < order.size(); ++i) {
        previous = std::max(previous, std::min(1.0, valid(values[order[i]]) * (order.size() - i)));
        adjusted[order[i]] = previous;
    }
    return adjusted;
}

std::string verdict(const Estimate& estimate, double p, double margin) {
    if (estimate.n < 30 || !std::isfinite(margin) || margin <= 0 || margin >= 1)
        return "inconclusive";
    if (estimate.ci.upper < 1 - margin && p < 0.05)
        return "better";
    if (estimate.ci.lower > 1 + margin && p < 0.05)
        return "worse";
    if (estimate.ci.lower >= 1 - margin && estimate.ci.upper <= 1 + margin)
        return "same";
    return "inconclusive";
}

std::optional<EventEstimate> exact_events(std::span<const Pair> pairs) {
    if (pairs.empty())
        return std::nullopt;
    EventEstimate result;
    result.n = pairs.size();
    for (auto pair : pairs) {
        if ((pair.a != 0 && pair.a != 1) || (pair.b != 0 && pair.b != 1))
            return std::nullopt;
        result.a_events += pair.a == 1;
        result.b_events += pair.b == 1;
        result.a_only += pair.a == 1 && pair.b == 0;
        result.b_only += pair.a == 0 && pair.b == 1;
    }
    result.p = binomial_two_sided(result.a_only, result.b_only);
    return result;
}
} // namespace pulp::bench
