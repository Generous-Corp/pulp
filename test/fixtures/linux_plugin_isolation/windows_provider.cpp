// SPDX-License-Identifier: MIT

// Each DLL has the same filename and export, with a distinct return value.
extern "C" __declspec(dllexport) int pulp_test_vellum_provider_marker() {
    return PULP_ISOLATION_MARKER;
}
