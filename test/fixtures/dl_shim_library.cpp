// SPDX-License-Identifier: MIT
//
// Two libraries for the dl_shim test: with PULP_DL_SHIM_FIXTURE_DEPENDENT the
// one that needs the other, without it the one that is needed.

#if defined(PULP_DL_SHIM_FIXTURE_DEPENDENT)
extern "C" __declspec(dllimport) int pulp_dl_shim_fixture_value();
extern "C" __declspec(dllexport) int pulp_dl_shim_fixture_answer() {
    return pulp_dl_shim_fixture_value() + 1;
}
#else
extern "C" __declspec(dllexport) int pulp_dl_shim_fixture_value() {
    return 41;
}
#endif
