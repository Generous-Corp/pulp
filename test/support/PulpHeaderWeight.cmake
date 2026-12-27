# pulp_add_header_weight_test(NAME HEADER <path> USAGE <target> FORBID <regex>
#                             MAX_LINES <n> [MAX_LINES_LIBSTDCXX <n>]
#                             [DEFINITIONS ...])
# Registers a ctest that preprocesses HEADER on its own with USAGE's interface
# include directories and definitions, and fails when it pulls in a header
# matching FORBID or grows past MAX_LINES (see check_header_weight.cmake).
function(pulp_add_header_weight_test name)
    cmake_parse_arguments(PARSE_ARGV 1 _hw ""
        "HEADER;USAGE;FORBID;MAX_LINES;MAX_LINES_LIBSTDCXX" "DEFINITIONS;LABELS")
    # The usage requirements go through a response file the compiler reads,
    # so definitions with spaces or quotes survive.
    set(_includes "$<TARGET_PROPERTY:${_hw_USAGE},INTERFACE_INCLUDE_DIRECTORIES>")
    set(_defines "$<TARGET_PROPERTY:${_hw_USAGE},INTERFACE_COMPILE_DEFINITIONS>")
    set(_rsp "${CMAKE_CURRENT_BINARY_DIR}/header_weight/${name}.rsp")
    set(_extra "")
    foreach(_def IN LISTS _hw_DEFINITIONS)
        string(APPEND _extra "\"-D${_def}\"\n")
    endforeach()
    if(APPLE AND CMAKE_OSX_SYSROOT)
        string(APPEND _extra "-isysroot\n\"${CMAKE_OSX_SYSROOT}\"\n")
    endif()
    file(GENERATE OUTPUT "${_rsp}" CONTENT
"$<$<BOOL:${_includes}>:\"-I$<JOIN:${_includes},\"\n\"-I>\"\n>$<$<BOOL:${_defines}>:\"-D$<JOIN:${_defines},\"\n\"-D>\"\n>${_extra}")
    # The line budgets are measured on the Release toolchain. A macOS SDK older
    # than 26 (the macos-15 runners of the AddressSanitizer and -O0 lanes)
    # preprocesses the same headers to about 18% more lines, which says nothing
    # about header weight, so those builds, and AddressSanitizer builds, skip the
    # line budget. The forbidden-header check runs in every build.
    set(_relax_budget 0)
    set(_relax_reason "")
    if(PULP_SANITIZER STREQUAL "address")
        set(_relax_budget 1)
        set(_relax_reason "AddressSanitizer build")
    endif()
    if(APPLE)
        if(NOT DEFINED PULP_HEADER_WEIGHT_SDK_VERSION)
            set(_sdk_version "")
            if(CMAKE_OSX_SYSROOT AND EXISTS "${CMAKE_OSX_SYSROOT}/SDKSettings.json")
                file(READ "${CMAKE_OSX_SYSROOT}/SDKSettings.json" _sdk_settings)
                string(JSON _sdk_version ERROR_VARIABLE _sdk_error GET "${_sdk_settings}" Version)
            else()
                execute_process(COMMAND xcrun --show-sdk-version
                    OUTPUT_VARIABLE _sdk_version OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
            endif()
        else()
            set(_sdk_version "${PULP_HEADER_WEIGHT_SDK_VERSION}")
        endif()
        # An unreadable version enforces the budget.
        if(_sdk_version MATCHES "^[0-9]+" AND _sdk_version VERSION_LESS 26)
            set(_relax_budget 1)
            set(_relax_reason "macOS SDK ${_sdk_version} is older than 26")
        endif()
    endif()
    # A passing test prints nothing under ctest, so say it at configure too.
    if(_relax_budget)
        message(STATUS "${name}: line budget of ${_hw_MAX_LINES} skipped: ${_relax_reason}")
    endif()
    add_test(NAME ${name}
        COMMAND ${CMAKE_COMMAND}
            "-DCOMPILER=${CMAKE_CXX_COMPILER}"
            "-DFLAGS=@${_rsp}"
            "-DHEADER=${_hw_HEADER}"
            "-DFORBID=${_hw_FORBID}"
            "-DMAX_LINES=${_hw_MAX_LINES}"
            "-DMAX_LINES_LIBSTDCXX=${_hw_MAX_LINES_LIBSTDCXX}"
            "-DRELAX_LINE_BUDGET=${_relax_budget}"
            "-DSYSROOT=${CMAKE_OSX_SYSROOT}"
            "-DRELAX_REASON=${_relax_reason}"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/header_weight"
            -P "${PULP_ROOT_DIR}/test/support/check_header_weight.cmake")
    if(NOT _hw_LABELS)
        set(_hw_LABELS header-weight)
    endif()
    set_tests_properties(${name} PROPERTIES LABELS "${_hw_LABELS}")
endfunction()
