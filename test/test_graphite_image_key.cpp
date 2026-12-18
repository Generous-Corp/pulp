#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "../core/render/src/graphite_image_provider.hpp"

#include <cstdint>
#include <unordered_map>

TEST_CASE("Graphite image cache keys preserve high ID bits", "[render][graphite-image-key]") {
    using pulp::render::detail::GraphiteImageKey;
    using pulp::render::detail::GraphiteImageKeyHash;

    const bool mipmapped = GENERATE(false, true);
    const unsigned high_bit = GENERATE(32u, 63u);
    CAPTURE(mipmapped, high_bit);

    const GraphiteImageKey low{42, mipmapped};
    const GraphiteImageKey high{low.image_id | (std::uint64_t{1} << high_bit), mipmapped};
    const GraphiteImageKey same_high{high.image_id, mipmapped};
    const GraphiteImageKey other_mipmap{high.image_id, !mipmapped};

    std::unordered_map<GraphiteImageKey, int, GraphiteImageKeyHash> entries;
    const auto hash = entries.hash_function();

    CHECK(low != high);
    CHECK(hash(low) != hash(high));
    CHECK(high == same_high);
    CHECK(hash(high) == hash(same_high));
    CHECK(high != other_mipmap);
    CHECK(hash(high) != hash(other_mipmap));
    CHECK(hash(low) != hash(other_mipmap));

    CHECK(entries.emplace(low, 1).second);
    CHECK(entries.emplace(high, 2).second);
    CHECK(entries.emplace(other_mipmap, 3).second);
    CHECK(entries.at(low) == 1);
    CHECK(entries.at(same_high) == 2);
    CHECK(entries.at(other_mipmap) == 3);
}
