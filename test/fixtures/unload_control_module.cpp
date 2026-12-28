// Control for test_clap_unload.cpp: no thread locals and no Objective-C, so
// dlclose() must unmap it. Proves the test can see an unload.
extern "C" __attribute__((visibility("default"))) int pulp_unload_control() {
    return 1;
}
