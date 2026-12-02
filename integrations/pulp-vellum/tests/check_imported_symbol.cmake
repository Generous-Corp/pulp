# Fails unless BINARY imports an undefined symbol whose name contains SYMBOL.
# `nm -u` lists the undefined symbols; a control symbol every C++ binary
# imports proves the listing is not blind before an absence is reported.
#   cmake -DSYMBOL=<substring> -P check_imported_symbol.cmake <binary>
# (-DBINARY=<path> works too).
if(NOT DEFINED BINARY)
    math(EXPR _last "${CMAKE_ARGC} - 1")
    set(BINARY "${CMAKE_ARGV${_last}}")
endif()
find_program(_nm NAMES nm REQUIRED)
execute_process(COMMAND "${_nm}" -u "${BINARY}"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "nm -u ${BINARY} failed (${_rc}): ${_err}")
endif()
string(FIND "${_out}" "__Znwm" _control)
if(_control EQUAL -1)
    message(FATAL_ERROR "nm -u ${BINARY} lists no operator new; the symbol listing is blind")
endif()
string(FIND "${_out}" "${SYMBOL}" _found)
if(_found EQUAL -1)
    message(FATAL_ERROR "${BINARY} does not import ${SYMBOL}")
endif()
message(STATUS "${BINARY} imports ${SYMBOL}")
