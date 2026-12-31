// Keep this public header first so its type dependencies cannot be supplied by
// another format header included before it.
#include <pulp/format/vst3_plug_view.hpp>

#include <catch2/catch_test_macros.hpp>

TEST_CASE("vst3_plug_view.hpp is self-contained", "[vst3][headers]") {
    STATIC_REQUIRE(sizeof(std::shared_ptr<pulp::format::vst3::RememberedEditorSize>) > 0);
}
