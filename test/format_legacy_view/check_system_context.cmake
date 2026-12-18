cmake_minimum_required(VERSION 3.24)
# Validate the configured CMake target context used by the UI-free closure.
file(STRINGS "${SYSTEM_FILE}" SYSTEM_ARGS)
file(STRINGS "${INCLUDE_FILE}" INCLUDE_ARGS)
foreach(_required IN ITEMS
        "${ROOT}/system"
        "${ROOT}/conditional")
    if(NOT _required IN_LIST SYSTEM_ARGS)
        message(FATAL_ERROR "system include is missing from configured closure: ${_required}\n${SYSTEM_ARGS}")
    endif()
endforeach()
if("${ROOT}/inactive" IN_LIST SYSTEM_ARGS OR "${ROOT}/link-only" IN_LIST SYSTEM_ARGS)
    message(FATAL_ERROR "inactive or LINK_ONLY system include leaked into compile closure: ${SYSTEM_ARGS}")
endif()
if(NOT "${ROOT}/plain" IN_LIST INCLUDE_ARGS)
    message(FATAL_ERROR "plain transitive include is missing from configured closure: ${INCLUDE_ARGS}")
endif()
list(FIND INCLUDE_ARGS "${ROOT}/lookup-first" _lookup_first)
list(FIND INCLUDE_ARGS "${ROOT}/lookup-second" _lookup_second)
if(_lookup_first LESS 0 OR _lookup_second LESS 0 OR _lookup_first GREATER _lookup_second)
    message(FATAL_ERROR
        "effective compile include lookup order changed: ${INCLUDE_ARGS}")
endif()
