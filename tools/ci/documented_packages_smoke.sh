#!/usr/bin/env bash
# documented_packages_smoke.sh SDK_PREFIX
#
# Builds a plug-in with an editor against an installed SDK in a clean Ubuntu
# container that has only the packages docs/guides/platforms/linux.md names,
# and runs the SDK's own `pulp doctor` check there. An SDK that needs a package
# the guide leaves out fails here, not on a new user's machine.
set -euo pipefail

prefix=$(cd "$1" && pwd)
root=$(cd "$(dirname "$0")/../.." && pwd)
packages=$(sed -n 's/^sudo apt-get install \(build-essential .*\)$/\1/p' \
    "$root/docs/guides/platforms/linux.md" | head -1)
[ -n "$packages" ] || { echo "error: no package list in the Linux guide" >&2; exit 1; }
echo "documented packages: $packages"

exec docker run --rm -i -v "$prefix:/sdk:ro" -e PACKAGES="$packages" ubuntu:24.04 bash -euo pipefail <<'IN'
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends $PACKAGES >/dev/null
mkdir -p /w/src && cd /w
cat > src/gain.cpp <<'CPP'
#include <pulp/format/processor.hpp>
struct Gain : pulp::format::Processor {
    pulp::format::PluginDescriptor descriptor() const override {
        return {.name = "Gain", .manufacturer = "Pulp", .bundle_id = "audio.pulp.smoke",
                .version = "1.0.0"};
    }
    void define_parameters(pulp::state::StateStore&) override {}
    void prepare(const pulp::format::PrepareContext&) override {}
    void process(pulp::audio::BufferView<float>&, const pulp::audio::BufferView<const float>&,
                 pulp::midi::MidiBuffer&, pulp::midi::MidiBuffer&,
                 const pulp::format::ProcessContext&) override {}
};
std::unique_ptr<pulp::format::Processor> make_gain() { return std::make_unique<Gain>(); }
CPP
cat > src/clap_entry.cpp <<'CPP'
#include <pulp/format/clap_entry.hpp>
std::unique_ptr<pulp::format::Processor> make_gain();
PULP_CLAP_PLUGIN(make_gain)
CPP
cat > CMakeLists.txt <<'CMAKE'
cmake_minimum_required(VERSION 3.24)
project(Gain VERSION 1.0.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(Pulp REQUIRED)
set(PULP_PLUGIN_ENTRY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src")
pulp_add_plugin(Gain SOURCES src/gain.cpp FORMATS CLAP PLUGIN_NAME "Gain"
    BUNDLE_ID audio.pulp.smoke MANUFACTURER Pulp VERSION 1.0.0)
CMAKE
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/sdk
cmake --build build --target Gain_CLAP -j4
module=$(find build -name '*.clap' -type f | head -1)
test -n "$module"
if ldd -r "$module" 2>&1 | grep -E 'not found|undefined symbol'; then exit 1; fi
/sdk/bin/pulp-cpp doctor --only "dev headers"
echo "OK: the documented packages build a plug-in with an editor."
IN
