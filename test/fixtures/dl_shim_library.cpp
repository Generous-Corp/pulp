// SPDX-License-Identifier: MIT
//
// Two libraries for the dl_shim test: with PULP_DL_SHIM_FIXTURE_DEPENDENT the
// one that needs the other, without it the one that is needed.

#if defined(_WIN32)
#define PULP_DL_SHIM_EXPORT __declspec(dllexport)
#define PULP_DL_SHIM_IMPORT __declspec(dllimport)
#else
#define PULP_DL_SHIM_EXPORT __attribute__((visibility("default")))
#define PULP_DL_SHIM_IMPORT
#endif

#if defined(PULP_DL_SHIM_FIXTURE_DEPENDENT)
extern "C" PULP_DL_SHIM_IMPORT int pulp_dl_shim_fixture_value();
extern "C" PULP_DL_SHIM_EXPORT int pulp_dl_shim_fixture_answer() {
    return pulp_dl_shim_fixture_value() + 1;
}
#else
extern "C" PULP_DL_SHIM_EXPORT int pulp_dl_shim_fixture_value() {
    return 41;
}
#endif
