# Links an object library behind an IMPORTED target.
#
# $<TARGET_OBJECTS:...> in an IMPORTED target's link libraries breaks every
# check_cxx_source_compiles that requires that target: CMake copies the link
# libraries into a scratch project, where the object target does not exist, and
# the configure stops. An ordinary INTERFACE library carries the objects instead,
# and the imported target names it only where it exists. The scratch project has
# no such target and links nothing for it.
function(pulp_link_objects_behind imported object_target)
    set(carrier "${object_target}-link")
    if(NOT TARGET ${carrier})
        add_library(${carrier} INTERFACE)
        target_link_libraries(${carrier} INTERFACE "$<TARGET_OBJECTS:${object_target}>")
        # Visual Studio does not build the objects first on account of the link
        # line alone: a program built by itself then stops with LNK1181.
        add_dependencies(${carrier} ${object_target})
    endif()
    set_property(TARGET ${imported} APPEND PROPERTY
        INTERFACE_LINK_LIBRARIES "$<TARGET_NAME_IF_EXISTS:${carrier}>")
endfunction()
