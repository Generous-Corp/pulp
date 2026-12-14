# Runs the create-template CLAP probe through its --editor, --tree and --drag
# paths against the fake automation module and checks what each path reported.
#
#   cmake -DPROBE=<probe> -DMODULE=<fake module> -DOUT_DIR=<dir> -P check_clap_probe.cmake

foreach(_var PROBE MODULE OUT_DIR)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "${_var} is required")
    endif()
endforeach()
file(REMOVE_RECURSE "${OUT_DIR}")
file(MAKE_DIRECTORY "${OUT_DIR}")
execute_process(
    COMMAND "${PROBE}" "${MODULE}" --editor "${OUT_DIR}/editor.png" --tree "${OUT_DIR}/tree.json"
            --drag 10 20 10 5 --param Gain
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err TIMEOUT 30)
set(_log "${_out}${_err}")
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the probe failed (${_rc}):\n${_log}")
endif()
# The drag reached the fake module's inject_input with all four arguments: the
# parameter moved and the module's reply came back through reply_json.
if(NOT _log MATCHES "param Gain before=0.25 after=0.75")
    message(FATAL_ERROR "the drag did not move the parameter:\n${_log}")
endif()
if(NOT _log MATCHES "drag reply [^\n]*\"hit\":\\{\"id\":\"gain\"")
    message(FATAL_ERROR "the drag's reply never reached the probe:\n${_log}")
endif()
# The tree is observe()'s reply, read after the drag.
file(READ "${OUT_DIR}/tree.json" _tree)
if(NOT _tree MATCHES "pulp.editor-automation.tree/1" OR NOT _tree MATCHES "\"value\":0.75")
    message(FATAL_ERROR "the written tree is not the module's reply after the drag: ${_tree}")
endif()
if(NOT _log MATCHES "captured 32x24 PNG")
    message(FATAL_ERROR "the editor frame was not captured:\n${_log}")
endif()
message(STATUS "create-template CLAP probe: editor, tree and drag paths ok")
