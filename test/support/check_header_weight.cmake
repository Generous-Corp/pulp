# Preprocesses a translation unit that includes only HEADER, with the
# consumer's include directories and definitions, and fails when the result
# pulls in a header matching FORBID or exceeds MAX_LINES preprocessed lines.
# Prints the measured size either way, with the compiler and SDK it was measured
# on, so a header's weight is visible in the test log and a budget measured on
# another toolchain is recognisable. COMPILER, FLAGS (a list), HEADER, FORBID and
# MAX_LINES are passed with -D; WORK is a scratch directory. SYSROOT (optional)
# names the Apple SDK. MAX_LINES_LIBSTDCXX (optional, -D) replaces MAX_LINES when
# the TU preprocesses against libstdc++, whose headers expand to more lines than
# libc++'s for the same includes. RELAX_LINE_BUDGET (optional, -D) skips
# only the MAX_LINES comparison: the forbidden-header check always runs.
foreach(_var COMPILER HEADER MAX_LINES WORK)
    if(NOT DEFINED ${_var} OR "${${_var}}" STREQUAL "")
        message(FATAL_ERROR "check_header_weight: ${_var} is required")
    endif()
endforeach()
file(MAKE_DIRECTORY "${WORK}")
string(MAKE_C_IDENTIFIER "${HEADER}" _id)
set(_tu "${WORK}/${_id}.cpp")
file(WRITE "${_tu}" "#include <${HEADER}>\n")
execute_process(
    COMMAND "${COMPILER}" ${FLAGS} -x c++ -std=c++20 -E -H "${_tu}"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "check_header_weight: ${HEADER} does not preprocess on its own:\n${_err}")
endif()
string(REGEX MATCHALL "\n" _newlines "${_out}")
list(LENGTH _newlines _lines)
string(REGEX MATCHALL "(^|\n)\\.+ [^\n]+" _included "${_err}")
list(LENGTH _included _headers)
execute_process(COMMAND "${COMPILER}" --version
    OUTPUT_VARIABLE _version ERROR_QUIET)
string(REGEX MATCH "^[^\r\n]+" _toolchain "${_version}")
if(CMAKE_HOST_APPLE)
    set(_sdk_query xcrun)
    if(DEFINED SYSROOT AND NOT "${SYSROOT}" STREQUAL "")
        list(APPEND _sdk_query --sdk "${SYSROOT}")
    endif()
    execute_process(COMMAND ${_sdk_query} --show-sdk-version
        OUTPUT_VARIABLE _sdk_version ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(_sdk_version)
        string(APPEND _toolchain ", SDK ${_sdk_version}")
    endif()
endif()
message(STATUS "${HEADER}: ${_lines} preprocessed lines, ${_headers} headers (${_toolchain})")
if(DEFINED FORBID AND NOT "${FORBID}" STREQUAL "")
    foreach(_line IN LISTS _included)
        if(_line MATCHES "${FORBID}")
            string(STRIP "${_line}" _line)
            message(FATAL_ERROR "${HEADER} pulls in a header it must not: ${_line}")
        endif()
    endforeach()
endif()
if(DEFINED MAX_LINES_LIBSTDCXX AND NOT "${MAX_LINES_LIBSTDCXX}" STREQUAL ""
        AND _err MATCHES "bits/c\\+\\+config\\.h")
    set(MAX_LINES "${MAX_LINES_LIBSTDCXX}")
    message(STATUS "${HEADER}: libstdc++ line budget of ${MAX_LINES}")
endif()
if(RELAX_LINE_BUDGET)
    message(STATUS "${HEADER}: line budget of ${MAX_LINES} skipped: ${RELAX_REASON}")
elseif(_lines GREATER MAX_LINES)
    message(FATAL_ERROR "${HEADER}: ${_lines} preprocessed lines, over its budget of ${MAX_LINES} (${_toolchain})")
endif()
