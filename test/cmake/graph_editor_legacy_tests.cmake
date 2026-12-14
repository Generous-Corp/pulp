# The suites of Pulp's own GraphEditorView (pulp::view-graph-editor, core/view/audio).
# That target is defined by core/view, which PULP_UI_FROM_VELLUM_IN_TREE leaves
# out; the node editor in that mode is pulp::vellum-graph
# (integrations/pulp-vellum-graph), whose suite and link-edge checks register
# from its own tests directory. So these suites exist only where the target does,
# and the in-tree mode reports them as retired.
pulp_tests_retired_in_vellum_mode(_pulp_retired pulp-test-group-graph-editor
    pulp-test-graph-editor-view pulp-test-graph-editor-open)
if(TARGET pulp::view-graph-editor AND NOT _pulp_retired)
    # GraphEditorView is deliberately absent from the view umbrellas, so its suites
    # share an executable that links pulp::view-graph-editor explicitly. Keep that link
    # direct so dropping the umbrella's audio-UI edge cannot be masked by another
    # target's transitive links.
    pulp_add_test_group(pulp-test-group-graph-editor LIBRARIES pulp::view pulp::view-graph-editor)

    # GraphEditorView tests
    pulp_add_test_suite(pulp-test-graph-editor-view GROUP pulp-test-group-graph-editor
        LIBRARIES pulp::view pulp::view-graph-editor)
    # GraphEditorView opening a node's plugin editor (first EditorAttachment consumer)
    pulp_add_test_suite(pulp-test-graph-editor-open GROUP pulp-test-group-graph-editor
        LIBRARIES pulp::view pulp::view-graph-editor)

    get_target_property(_pulp_graph_editor_links
        pulp-test-group-graph-editor LINK_LIBRARIES)
    foreach(_pulp_graph_editor_dependency IN ITEMS pulp::view pulp::view-graph-editor)
        list(FIND _pulp_graph_editor_links
            ${_pulp_graph_editor_dependency} _pulp_graph_editor_link_index)
        if(_pulp_graph_editor_link_index EQUAL -1)
            message(FATAL_ERROR
                "pulp-test-group-graph-editor must link ${_pulp_graph_editor_dependency} directly")
        endif()
    endforeach()
    unset(_pulp_graph_editor_dependency)
    unset(_pulp_graph_editor_link_index)
    unset(_pulp_graph_editor_links)
endif()
