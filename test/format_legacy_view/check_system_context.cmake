# Validate the configured CMake target context used by the UI-free closure.
file(STRINGS "${SYSTEM_FILE}" SYSTEM_ARGS)
file(STRINGS "${INCLUDE_FILE}" INCLUDE_ARGS)
foreach(_required IN ITEMS
        "${ROOT}/system"
        "${ROOT}/conditional")
    if(NOT "${SYSTEM_ARGS}" MATCHES "${_required}")
        message(FATAL_ERROR "system include is missing from configured closure: ${_required}\n${SYSTEM_ARGS}")
    endif()
endforeach()
if("${SYSTEM_ARGS}" MATCHES "${ROOT}/inactive" OR "${SYSTEM_ARGS}" MATCHES "${ROOT}/link-only")
    message(FATAL_ERROR "inactive or LINK_ONLY system include leaked into compile closure: ${SYSTEM_ARGS}")
endif()
if(NOT "${INCLUDE_ARGS}" MATCHES "${ROOT}/plain")
    message(FATAL_ERROR "plain transitive include is missing from configured closure: ${INCLUDE_ARGS}")
endif()
