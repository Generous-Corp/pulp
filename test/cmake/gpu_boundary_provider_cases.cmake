# The GPU-audio plug-in boundary suite's cases for Vellum's provider library.
#
# In a Vellum-UI tree whose GPU audio builds the Dawn shared-I/O provider, the
# suite compiles its provider cases (PULP_TEST_DAWN_FROM_PROVIDER) and its
# hidden provider-ownership case runs alone, under a ctest of its own: the
# provider's Dawn registry keeps the first bundle any CLAP instance announces,
# so that case needs a fresh process. One condition decides both, so the ctest
# is never registered for a case the suite does not compile.
#
# pulp_gpu_boundary_provider_cases(<suite-target> <definitions-variable>)
#   Appends the provider definition to <definitions-variable> and registers the
#   ownership ctest when the suite runs on Vellum's provider library.
function(pulp_gpu_boundary_provider_cases suite definitions_var)
    set(_on FALSE)
    if(PULP_UI_FROM_VELLUM_IN_TREE AND PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO)
        set(_on TRUE)
    endif()
    set(_definitions ${${definitions_var}})
    if(_on)
        list(APPEND _definitions PULP_TEST_DAWN_FROM_PROVIDER=1)
    endif()
    if(_on)
        add_test(NAME ${suite}-provider-ownership COMMAND ${suite} "[.provider-ownership]")
        set_tests_properties(${suite}-provider-ownership PROPERTIES RESOURCE_LOCK pulp_gpu)
    endif()
    set(${definitions_var} ${_definitions} PARENT_SCOPE)
endfunction()
