"""Declarative installed agent capability records."""
from agent_capability_registry_types import binding, capability

EXPORTS = [
    capability(
        domain='signal',
        status='experimental',
        rt_class='mixed',
        lifecycle={'construction': 'control',
         'prepare': 'control',
         'process': 'audio',
         'reset': 'audio',
         'release': 'control'},
        state_model='Explicit retained one-sample state and immutable prepared region bindings.',
        seed_model='none',
        input_domain='scalar audio and explicitly promoted parameters',
        output_domain='sample-synchronous audio',
        units=['samples', 'linear amplitude'],
        latency='zero reported region latency; each UnitDelay retains exactly one sample',
        tail='retained state until drained or reset',
        scheduling='bounded sample order within prepared blocks',
        key='signal.unit-delay',
        summary='Exact one-sample publish/commit memory.',
        determinism={'repeatability': 'bit_exact',
         'block_partition': 'invariant',
         'platform_scope': 'cross_platform',
         'transport_history': 'irrelevant'},
        _link_probes=[{'role': 'entrypoint',
          'binding': 'pulp::signal::UnitDelay',
          'operation': 'member_call',
          'member': 'process',
          'arguments': '1.0f'}],
        contract_version={'major': 1, 'minor': 0},
        evolution={'state': 'active', 'introduced_in': {'major': 1, 'minor': 0}},
        bindings=[
            binding(
                role='entrypoint',
                kind='cpp_type',
                include='pulp/signal/unit_delay.hpp',
                qualified_name='pulp::signal::UnitDelay',
                target='Pulp::signal',
            ),
        ],
    ),
    capability(
        domain='signal',
        status='experimental',
        rt_class='mixed',
        lifecycle={'construction': 'control',
         'prepare': 'control',
         'process': 'audio',
         'reset': 'audio',
         'release': 'control'},
        state_model='Explicit retained one-sample state and immutable prepared region bindings.',
        seed_model='none',
        input_domain='scalar audio and explicitly promoted parameters',
        output_domain='sample-synchronous audio',
        units=['samples', 'linear amplitude'],
        latency='zero reported region latency; each UnitDelay retains exactly one sample',
        tail='retained state until drained or reset',
        scheduling='bounded sample order within prepared blocks',
        key='signal.sample-region',
        summary='Bounded exact-version scalar feedback regions authored through isolated topology edits.',
        determinism={'repeatability': 'tolerance_bounded',
         'block_partition': 'invariant',
         'platform_scope': 'same_build',
         'transport_history': 'irrelevant'},
        _link_probes=[{'role': 'definition',
          'binding': 'pulp::host::SampleRegionDefinition',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'descriptor',
          'binding': 'pulp::host::SampleRegionDescriptor',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'result',
          'binding': 'pulp::host::SampleRegionResult',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'promoted_parameter',
          'binding': 'pulp::host::SampleRegionPromotedParameter',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'proof',
          'binding': 'pulp::host::SampleRegionProof',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'limits',
          'binding': 'pulp::host::SampleRegionLimits',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'kernel_config',
          'binding': 'pulp::host::SampleKernelConfig',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'kernel_descriptor',
          'binding': 'pulp::host::SampleKernelDescriptor',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'graph',
          'binding': 'pulp::host::SignalGraph',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'parameter_contract',
          'binding': 'pulp::host::SampleRegionParameterContract',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'register_graph',
          'binding': 'pulp::host::register_builtin_sample_region_types',
          'operation': 'function_call',
          'arguments': 'graph',
          'setup': 'pulp::host::SignalGraph graph;'},
         {'role': 'register_edit',
          'binding': 'pulp::host::register_builtin_sample_region_types',
          'operation': 'function_call',
          'arguments': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'begin_edit',
          'binding': 'pulp::host::SignalGraph::begin_prepared_topology_edit',
          'operation': 'member_function_call',
          'arguments': '',
          'object': 'pulp::host::SignalGraph{}'},
         {'role': 'edit_declare_sample_region',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::declare_sample_region',
          'operation': 'member_function_call',
          'arguments': 'pulp::host::SampleRegionDefinition{}',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'edit_remove_sample_region',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::remove_sample_region',
          'operation': 'member_function_call',
          'arguments': '1',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'edit_add_sample_region_member',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::add_sample_region_member',
          'operation': 'member_function_call',
          'arguments': '1, 1, pulp::host::SampleKernelConfig{}',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'edit_remove_sample_region_member',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::remove_sample_region_member',
          'operation': 'member_function_call',
          'arguments': '1, 1',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'edit_set_sample_kernel_config',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::set_sample_kernel_config',
          'operation': 'member_function_call',
          'arguments': '1, 1, pulp::host::SampleKernelConfig{}',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'edit_connect_in_sample_region',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::connect_in_sample_region',
          'operation': 'member_function_call',
          'arguments': '1, 1, 0, 2, 0',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'edit_prove_sample_region',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::prove_sample_region',
          'operation': 'member_function_call',
          'arguments': '1',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'edit_sample_region',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::sample_region',
          'operation': 'member_function_call',
          'arguments': '1',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'edit_sample_regions',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::sample_regions',
          'operation': 'member_function_call',
          'arguments': '',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'edit_sample_region_parameter_contract',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::sample_region_parameter_contract',
          'operation': 'member_function_call',
          'arguments': '',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'edit_prepare',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::prepare',
          'operation': 'member_function_call',
          'arguments': '48000.0, 64',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'edit_commit',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::commit',
          'operation': 'member_function_call',
          'arguments': '',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'},
         {'role': 'graph_prove_sample_region',
          'binding': 'pulp::host::SignalGraph::prove_sample_region',
          'operation': 'member_function_call',
          'arguments': '1',
          'object': 'pulp::host::SignalGraph{}'},
         {'role': 'graph_sample_region',
          'binding': 'pulp::host::SignalGraph::sample_region',
          'operation': 'member_function_call',
          'arguments': '1',
          'object': 'pulp::host::SignalGraph{}'},
         {'role': 'graph_sample_regions',
          'binding': 'pulp::host::SignalGraph::sample_regions',
          'operation': 'member_function_call',
          'arguments': '',
          'object': 'pulp::host::SignalGraph{}'},
         {'role': 'SampleRegionCandidate',
          'binding': 'pulp::host::SampleRegionCandidate',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'SampleRegionGraphProof',
          'binding': 'pulp::host::SampleRegionGraphProof',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'SampleRegionParserShape',
          'binding': 'pulp::host::SampleRegionParserShape',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'SampleRegionParserProof',
          'binding': 'pulp::host::SampleRegionParserProof',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'SampleRegionKernelNode',
          'binding': 'pulp::host::SampleRegionKernelNode',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'SampleRegionConnection',
          'binding': 'pulp::host::SampleRegionConnection',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'SampleRegionResourceStats',
          'binding': 'pulp::host::SampleRegionResourceStats',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'SampleRegionKernelRegistryView',
          'binding': 'pulp::host::SampleRegionKernelRegistryView',
          'operation': 'construct',
          'arguments': ''},
         {'role': 'proof_is_sample_region_v1_descriptor',
          'binding': 'pulp::host::is_sample_region_v1_descriptor',
          'operation': 'function_call',
          'arguments': 'pulp::host::SampleKernelDescriptor{}'},
         {'role': 'proof_sample_region_config_matches',
          'binding': 'pulp::host::sample_region_config_matches',
          'operation': 'function_call',
          'arguments': 'pulp::host::SampleKernelConfig{}, pulp::host::SampleKernelDescriptor{}'},
         {'role': 'proof_prove_sample_region',
          'binding': 'pulp::host::prove_sample_region',
          'operation': 'function_call',
          'arguments': 'pulp::host::SampleRegionCandidate{}'},
         {'role': 'proof_prove_sample_regions',
          'binding': 'pulp::host::prove_sample_regions',
          'operation': 'function_call',
          'arguments': '{}'},
         {'role': 'proof_prove_sample_region_parser_shape',
          'binding': 'pulp::host::prove_sample_region_parser_shape',
          'operation': 'function_call',
          'arguments': 'pulp::host::SampleRegionParserShape{}'},
         {'role': 'contract_from_regions',
          'binding': 'pulp::host::SampleRegionParameterContract::from_regions',
          'operation': 'function_call',
          'arguments': '{}'},
         {'role': 'contract_freeze',
          'binding': 'pulp::host::SampleRegionParameterContract::freeze',
          'operation': 'member_function_call',
          'arguments': '{}',
          'object': 'pulp::host::SampleRegionParameterContract::from_regions({})'},
         {'role': 'contract_bind',
          'binding': 'pulp::host::SampleRegionParameterContract::bind',
          'operation': 'member_function_call',
          'arguments': 'store',
          'object': 'contract',
          'setup': 'pulp::state::StateStore store; auto contract = '
                   'pulp::host::SampleRegionParameterContract::from_regions({}).freeze({});'},
         {'role': 'edit_bind_parameters',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::bind_sample_region_parameters',
          'operation': 'member_function_call',
          'arguments': '*binding',
          'object': '*edit',
          'setup': 'pulp::state::StateStore store; auto contract = '
                   'pulp::host::SampleRegionParameterContract::from_regions({}).freeze({}); auto '
                   'binding = contract.bind(store); if (!binding) return 1; pulp::host::SignalGraph '
                   'graph; auto edit = graph.begin_prepared_topology_edit();'},
         {'role': 'edit_add_exact_node',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::add_custom_node',
          'operation': 'member_function_call',
          'arguments': '"pulp.core.sample-region.input", 1, "Input"',
          'object': '*edit',
          'setup': 'pulp::host::SignalGraph graph; auto edit = graph.begin_prepared_topology_edit(); '
                   'pulp::host::register_builtin_sample_region_types(*edit);'},
         {'role': 'edit_connect',
          'binding': 'pulp::host::SignalGraph::PreparedTopologyEdit::connect',
          'operation': 'member_function_call',
          'arguments': '1, 0, 2, 0',
          'object': '*pulp::host::SignalGraph{}.begin_prepared_topology_edit()'}],
        contract_version={'major': 1, 'minor': 0},
        evolution={'state': 'active', 'introduced_in': {'major': 1, 'minor': 0}},
        bindings=[
            binding(
                role='definition',
                kind='cpp_type',
                include='pulp/host/sample_region_authoring.hpp',
                qualified_name='pulp::host::SampleRegionDefinition',
                target='Pulp::host',
            ),
            binding(
                role='descriptor',
                kind='cpp_type',
                include='pulp/host/sample_region_authoring.hpp',
                qualified_name='pulp::host::SampleRegionDescriptor',
                target='Pulp::host',
            ),
            binding(
                role='result',
                kind='cpp_type',
                include='pulp/host/sample_region_authoring.hpp',
                qualified_name='pulp::host::SampleRegionResult',
                target='Pulp::host',
            ),
            binding(
                role='promoted_parameter',
                kind='cpp_type',
                include='pulp/host/sample_region_authoring.hpp',
                qualified_name='pulp::host::SampleRegionPromotedParameter',
                target='Pulp::host',
            ),
            binding(
                role='proof',
                kind='cpp_type',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::SampleRegionProof',
                target='Pulp::host',
            ),
            binding(
                role='limits',
                kind='cpp_type',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::SampleRegionLimits',
                target='Pulp::host',
            ),
            binding(
                role='kernel_config',
                kind='cpp_type',
                include='pulp/host/custom_node_type.hpp',
                qualified_name='pulp::host::SampleKernelConfig',
                target='Pulp::host',
            ),
            binding(
                role='kernel_descriptor',
                kind='cpp_type',
                include='pulp/host/custom_node_type.hpp',
                qualified_name='pulp::host::SampleKernelDescriptor',
                target='Pulp::host',
            ),
            binding(
                role='graph',
                kind='cpp_type',
                include='pulp/host/signal_graph.hpp',
                qualified_name='pulp::host::SignalGraph',
                target='Pulp::host',
            ),
            binding(
                role='parameter_contract',
                kind='cpp_type',
                include='pulp/host/sample_region_parameters.hpp',
                qualified_name='pulp::host::SampleRegionParameterContract',
                target='Pulp::host',
            ),
            binding(
                role='register_graph',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::register_builtin_sample_region_types',
                target='Pulp::host',
                address_expression='static_cast<bool (*)(pulp::host::SignalGraph&)>(&pulp::host::register_builtin_sample_region_types)',
            ),
            binding(
                role='register_edit',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::register_builtin_sample_region_types',
                target='Pulp::host',
                address_expression='static_cast<bool (*)(pulp::host::SignalGraph::PreparedTopologyEdit&)>(&pulp::host::register_builtin_sample_region_types)',
            ),
            binding(
                role='begin_edit',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::begin_prepared_topology_edit',
                target='Pulp::host',
            ),
            binding(
                role='edit_declare_sample_region',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::declare_sample_region',
                target='Pulp::host',
            ),
            binding(
                role='edit_remove_sample_region',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::remove_sample_region',
                target='Pulp::host',
            ),
            binding(
                role='edit_add_sample_region_member',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::add_sample_region_member',
                target='Pulp::host',
            ),
            binding(
                role='edit_remove_sample_region_member',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::remove_sample_region_member',
                target='Pulp::host',
            ),
            binding(
                role='edit_set_sample_kernel_config',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::set_sample_kernel_config',
                target='Pulp::host',
            ),
            binding(
                role='edit_connect_in_sample_region',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::connect_in_sample_region',
                target='Pulp::host',
            ),
            binding(
                role='edit_prove_sample_region',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::prove_sample_region',
                target='Pulp::host',
            ),
            binding(
                role='edit_sample_region',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::sample_region',
                target='Pulp::host',
            ),
            binding(
                role='edit_sample_regions',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::sample_regions',
                target='Pulp::host',
            ),
            binding(
                role='edit_sample_region_parameter_contract',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::sample_region_parameter_contract',
                target='Pulp::host',
            ),
            binding(
                role='edit_prepare',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::prepare',
                target='Pulp::host',
            ),
            binding(
                role='edit_commit',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::commit',
                target='Pulp::host',
            ),
            binding(
                role='graph_prove_sample_region',
                kind='cpp_function',
                include='pulp/host/signal_graph_runtime.hpp',
                qualified_name='pulp::host::SignalGraph::prove_sample_region',
                target='Pulp::host',
            ),
            binding(
                role='graph_sample_region',
                kind='cpp_function',
                include='pulp/host/signal_graph_runtime.hpp',
                qualified_name='pulp::host::SignalGraph::sample_region',
                target='Pulp::host',
            ),
            binding(
                role='graph_sample_regions',
                kind='cpp_function',
                include='pulp/host/signal_graph_runtime.hpp',
                qualified_name='pulp::host::SignalGraph::sample_regions',
                target='Pulp::host',
            ),
            binding(
                role='SampleRegionCandidate',
                kind='cpp_type',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::SampleRegionCandidate',
                target='Pulp::host',
            ),
            binding(
                role='SampleRegionGraphProof',
                kind='cpp_type',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::SampleRegionGraphProof',
                target='Pulp::host',
            ),
            binding(
                role='SampleRegionParserShape',
                kind='cpp_type',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::SampleRegionParserShape',
                target='Pulp::host',
            ),
            binding(
                role='SampleRegionParserProof',
                kind='cpp_type',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::SampleRegionParserProof',
                target='Pulp::host',
            ),
            binding(
                role='SampleRegionKernelNode',
                kind='cpp_type',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::SampleRegionKernelNode',
                target='Pulp::host',
            ),
            binding(
                role='SampleRegionConnection',
                kind='cpp_type',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::SampleRegionConnection',
                target='Pulp::host',
            ),
            binding(
                role='SampleRegionResourceStats',
                kind='cpp_type',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::SampleRegionResourceStats',
                target='Pulp::host',
            ),
            binding(
                role='SampleRegionKernelRegistryView',
                kind='cpp_type',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::SampleRegionKernelRegistryView',
                target='Pulp::host',
            ),
            binding(
                role='proof_is_sample_region_v1_descriptor',
                kind='cpp_function',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::is_sample_region_v1_descriptor',
                target='Pulp::host',
            ),
            binding(
                role='proof_sample_region_config_matches',
                kind='cpp_function',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::sample_region_config_matches',
                target='Pulp::host',
            ),
            binding(
                role='proof_prove_sample_region',
                kind='cpp_function',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::prove_sample_region',
                target='Pulp::host',
            ),
            binding(
                role='proof_prove_sample_regions',
                kind='cpp_function',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::prove_sample_regions',
                target='Pulp::host',
            ),
            binding(
                role='proof_prove_sample_region_parser_shape',
                kind='cpp_function',
                include='pulp/host/sample_region_proof.hpp',
                qualified_name='pulp::host::prove_sample_region_parser_shape',
                target='Pulp::host',
            ),
            binding(
                role='contract_from_regions',
                kind='cpp_function',
                include='pulp/host/sample_region_parameters.hpp',
                qualified_name='pulp::host::SampleRegionParameterContract::from_regions',
                target='Pulp::host',
            ),
            binding(
                role='contract_freeze',
                kind='cpp_function',
                include='pulp/host/sample_region_parameters.hpp',
                qualified_name='pulp::host::SampleRegionParameterContract::freeze',
                target='Pulp::host',
            ),
            binding(
                role='contract_bind',
                kind='cpp_function',
                include='pulp/host/sample_region_parameters.hpp',
                qualified_name='pulp::host::SampleRegionParameterContract::bind',
                target='Pulp::host',
            ),
            binding(
                role='edit_bind_parameters',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::bind_sample_region_parameters',
                target='Pulp::host',
            ),
            binding(
                role='edit_add_exact_node',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::add_custom_node',
                target='Pulp::host',
                address_expression='static_cast<pulp::host::NodeId (pulp::host::SignalGraph::PreparedTopologyEdit::*)(std::string_view, int, const std::string&)>(&pulp::host::SignalGraph::PreparedTopologyEdit::add_custom_node)',
            ),
            binding(
                role='edit_connect',
                kind='cpp_function',
                include='pulp/host/signal_graph_prepared_topology_edit.hpp',
                qualified_name='pulp::host::SignalGraph::PreparedTopologyEdit::connect',
                address_expression='static_cast<bool (pulp::host::SignalGraph::PreparedTopologyEdit::*)(pulp::host::NodeId, pulp::host::PortIndex, pulp::host::NodeId, pulp::host::PortIndex)>(&pulp::host::SignalGraph::PreparedTopologyEdit::connect)',
                target='Pulp::host',
            ),
        ],
    ),
    capability(
        key="signal.streaming-analysis-frontends", domain="signal",
        summary="Prepared streaming chroma and onset-novelty analysis frontends.",
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control; may allocate retained FFT storage",
                   "process": "audio analysis owner", "reset": "audio analysis owner",
                   "release": "destruction off audio"},
        state_model=(
            "Fixed-capacity window, history, and scratch plus retained FFT storage and "
            "cadence, timestamp, chroma, and novelty state."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="prepared planar finite audio blocks",
        output_domain="timestamped chroma or onset-novelty frames",
        units=["samples", "frames", "hertz", "normalized magnitude"],
        latency="analysis readiness N-1 samples; chroma center lookback N/2",
        tail="no padded analysis tail", scheduling="streaming hop cadence",
        bindings=[
            binding(role="chroma", kind="cpp_type", include="pulp/signal/analysis_frontends.hpp",
                    qualified_name="pulp::signal::ChromaFrontEndT<float>", target="Pulp::signal"),
            binding(role="onset_novelty", kind="cpp_type", include="pulp/signal/analysis_frontends.hpp",
                    qualified_name="pulp::signal::OnsetNoveltyFrontEndT<float>", target="Pulp::signal"),
        ],
        _link_probes=[
            {"role": "chroma", "binding": "pulp::signal::ChromaFrontEndT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "onset_novelty", "binding": "pulp::signal::OnsetNoveltyFrontEndT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
        ],
    ),
    capability(
        key="signal.spectral-feature-frontends", domain="signal",
        summary=(
            "Prepared streaming spectral centroid, flatness, rolloff, and normalized flux "
            "feature frames for bounded modulation consumers."
        ),
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control; may allocate retained FFT storage",
                   "process": "audio analysis owner", "reset": "audio analysis owner",
                   "release": "destruction off audio"},
        state_model=(
            "Fixed-capacity window, FFT scratch, previous normalized spectrum, cadence, "
            "timestamp, sequence, and current feature frame."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="prepared planar finite audio blocks",
        output_domain=(
            "timestamped centroid, flatness, 85-percent power rolloff, and gain-invariant "
            "normalized flux frames"
        ),
        units=["samples", "frames", "hertz", "normalized magnitude", "ratio"],
        latency="analysis center lookback N/2; startup N samples",
        tail="no padded analysis tail", scheduling="streaming hop cadence",
        bindings=[
            binding(role="entrypoint", kind="cpp_type",
                    include="pulp/signal/spectral_feature_frontends.hpp",
                    qualified_name="pulp::signal::SpectralFeatureFrontEndT<float>",
                    target="Pulp::signal"),
            binding(role="frame", kind="cpp_type",
                    include="pulp/signal/spectral_feature_frontends.hpp",
                    qualified_name="pulp::signal::SpectralFeatureFrameT<float>",
                    target="Pulp::signal"),
        ],
        _link_probes=[
            {"role": "entrypoint", "binding": "pulp::signal::SpectralFeatureFrontEndT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "frame", "binding": "pulp::signal::SpectralFeatureFrameT<float>",
             "operation": "construct", "arguments": ""},
        ],
    ),
    capability(
        key="signal.routing-primitives", domain="signal",
        summary=(
            "Bounded matrix, mid-side, N-way crossfade, click-free switching, and path-latency "
            "alignment primitives."
        ),
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control for matrix and aligner storage",
                   "process": "audio", "reset": "audio", "release": "destruction off audio"},
        state_model=(
            "Fixed matrix ramps and switch weights plus prepared bounded per-path delay storage."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio buffers, signed gains, path positions, and intrinsic latencies",
        output_domain="routed, transformed, switched, and latency-aligned audio",
        units=["samples", "frames", "linear gain", "path index"],
        latency="zero except aligner maximum declared path latency",
        tail="prepared delay history until drained or reset", scheduling="sample-continuous",
        bindings=[
            binding(role="matrix", kind="cpp_type", include="pulp/signal/audio_matrix_mixer.hpp",
                    qualified_name="pulp::signal::AudioMatrixMixerT<float>", target="Pulp::signal"),
            binding(role="mid_side", kind="cpp_function", include="pulp/signal/mid_side.hpp",
                    qualified_name="pulp::signal::mid_side_encode_block<float>", target="Pulp::signal",
                    address_expression=("static_cast<bool (*)(const float*, const float*, float*, "
                                        "float*, std::size_t) noexcept>("
                                        "&pulp::signal::mid_side_encode_block<float>)")),
            binding(role="nway", kind="cpp_function", include="pulp/signal/nway_crossfade.hpp",
                    qualified_name="pulp::signal::nway_constant_power_gains<float>", target="Pulp::signal",
                    address_expression=("static_cast<bool (*)(float, std::span<float>) noexcept>("
                                        "&pulp::signal::nway_constant_power_gains<float>)")),
            binding(role="aligner", kind="cpp_type", include="pulp/signal/path_latency_aligner.hpp",
                    qualified_name="pulp::signal::PathLatencyAlignerT<float>", target="Pulp::signal"),
            binding(role="switcher", kind="cpp_type", include="pulp/signal/path_switcher.hpp",
                    qualified_name="pulp::signal::ClickFreePathSwitcherT<float>", target="Pulp::signal"),
        ],
        _link_probes=[
            {"role": "matrix", "binding": "pulp::signal::AudioMatrixMixerT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "mid_side", "binding": "pulp::signal::mid_side_encode_block<float>",
             "operation": "function_call", "arguments": "nullptr, nullptr, nullptr, nullptr, 0"},
            {"role": "nway", "binding": "pulp::signal::nway_constant_power_gains<float>",
             "operation": "function_call", "arguments": "0.0f, std::span<float>{}"},
            {"role": "aligner", "binding": "pulp::signal::PathLatencyAlignerT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "switcher", "binding": "pulp::signal::ClickFreePathSwitcherT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
        ],
    ),
    capability(
        key="signal.modulation-primitives", domain="signal",
        summary="Shared curve vocabulary, bounded breakpoint envelopes, and rise/fall generators.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control configuration",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed-capacity breakpoint program plus sample phase and stage state.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="authored endpoints, curves, sample durations, and triggers",
        output_domain="sample-synchronous caller-domain modulation values",
        units=["samples", "frames", "caller-defined value", "normalized progress"],
        latency="zero", tail="program-defined until idle", scheduling="sample-synchronous",
        bindings=[
            binding(role="curve", kind="cpp_type", include="pulp/signal/modulation_curve.hpp",
                    qualified_name="pulp::signal::ModulationCurve", target="Pulp::signal"),
            binding(role="breakpoint", kind="cpp_type", include="pulp/signal/breakpoint_envelope.hpp",
                    qualified_name="pulp::signal::BreakpointEnvelopeT<float>", target="Pulp::signal"),
            binding(role="rise_fall", kind="cpp_type", include="pulp/signal/rise_fall_generator.hpp",
                    qualified_name="pulp::signal::RiseFallGeneratorT<float>", target="Pulp::signal"),
        ],
        _link_probes=[
            {"role": "curve", "binding": "pulp::signal::ModulationCurve",
             "operation": "construct", "arguments": ""},
            {"role": "breakpoint", "binding": "pulp::signal::BreakpointEnvelopeT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "rise_fall", "binding": "pulp::signal::RiseFallGeneratorT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
        ],
    ),
    capability(
        key="signal.dither-quantizer", domain="signal",
        summary="Seeded quantization with selectable TPDF dither and first- or second-order shaping.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "none", "process": "audio",
                   "reset": "audio", "release": "none"},
        state_model="Fixed random generator and first- or second-order quantization error feedback.",
        seed_model="public uint32 seed",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio samples, bit depth, dither mode, and shaping order",
        output_domain="quantized audio samples", units=["samples", "bits", "normalized amplitude"],
        latency="zero", tail="continuous dither while enabled; reset clears error state",
        scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/dither.hpp",
                         qualified_name="pulp::signal::DitherQuantizerT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::DitherQuantizerT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.custom-node-events", domain="signal",
        status="experimental",
        # Emission widens what this capability produces, and the contract gate
        # classifies any change to a non-binding contract field as breaking, so
        # the major moves rather than the minor.
        contract_version={"major": 2, "minor": 0},
        evolution={"state": "active", "introduced_in": {"major": 1, "minor": 0}},
        summary="A Custom graph node reads the inbound MIDI the graph already gathered for it.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control", "process": "audio",
                   "reset": "audio", "release": "control"},
        state_model="Whatever the registered type's own instance carries; the lane itself holds none.",
        seed_model="none",
        # not_promised, not bit_exact: the observable output of this lane is
        # whatever the registrant's own callback writes, so the graph cannot
        # promise repeatability on its behalf. What the graph does guarantee is
        # that the routed path and the reference walk deliver the same events.
        determinism={"repeatability": "not_promised", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="the node's gathered inbound MIDI for the block, which may be absent",
        output_domain="audio written by the registered callback, plus any MIDI it emits into the block's output buffer",
        units=["samples"],
        latency="declared by the registered type", tail="zero",
        scheduling="block-synchronous",
        bindings=[
            binding(role="event_block", kind="cpp_type",
                    include="pulp/host/custom_node_events.hpp",
                    qualified_name="pulp::host::CustomNodeEventBlock", target="Pulp::host"),
            binding(role="node_type", kind="cpp_type",
                    include="pulp/host/custom_node_type.hpp",
                    qualified_name="pulp::host::CustomNodeType", target="Pulp::host"),
        ],
        _link_probes=[
            {"role": "event_block", "binding": "pulp::host::CustomNodeEventBlock",
             "operation": "construct", "arguments": ""},
            {"role": "node_type", "binding": "pulp::host::CustomNodeType",
             "operation": "member_call", "member": "consumes_events", "arguments": ""},
        ],
    ),
    capability(
        key="signal.stochastic-sources", domain="signal",
        summary="Seeded dust, LFSR, tilted continuous noise, and velvet-noise grid sources.",
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control configuration and NoiseTilt prepare",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed integer RNG, LFSR, and grid state plus fixed NoiseTilt biquad state.",
        seed_model="public seed per instance",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="seed, event density, register mask, spectral tilt, and level",
        output_domain="bounded stochastic audio samples, impulses, and control values",
        units=["samples", "hertz", "decibels per octave", "normalized amplitude"],
        latency="zero", tail="zero", scheduling="sample-synchronous",
        bindings=[
            binding(role="dust", kind="cpp_type", include="pulp/signal/dust.hpp",
                    qualified_name="pulp::signal::DustT<float>", target="Pulp::signal"),
            binding(role="lfsr", kind="cpp_type", include="pulp/signal/lfsr.hpp",
                    qualified_name="pulp::signal::LfsrT<float>", target="Pulp::signal"),
            binding(role="tilt", kind="cpp_type", include="pulp/signal/noise_tilt.hpp",
                    qualified_name="pulp::signal::NoiseTiltT<float>", target="Pulp::signal"),
            binding(role="velvet", kind="cpp_type", include="pulp/signal/velvet_noise.hpp",
                    qualified_name="pulp::signal::VelvetNoiseGridT<float>", target="Pulp::signal"),
        ],
        _link_probes=[
            {"role": role, "binding": name, "operation": "member_call", "member": "reset", "arguments": ""}
            for role, name in [
                ("dust", "pulp::signal::DustT<float>"), ("lfsr", "pulp::signal::LfsrT<float>"),
                ("tilt", "pulp::signal::NoiseTiltT<float>"),
                ("velvet", "pulp::signal::VelvetNoiseGridT<float>"),
            ]
        ],
    ),
    capability(
        key="signal.fm-operator-engine", domain="signal",
        summary="Fixed-capacity eight-operator FM and phase-modulation synthesis engine.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control", "process": "audio",
                   "reset": "audio", "release": "none"},
        state_model="Fixed operator routing, phase, feedback, and linear envelope state.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="note frequency, velocity, operator settings, and routing matrices",
        output_domain="mono FM or phase-modulated audio",
        units=["samples", "hertz", "frames", "linear gain", "radians"],
        latency="zero", tail="exact longest configured release", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/fm_operator_engine.hpp",
                         qualified_name="pulp::signal::FmOperatorEngineT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::FmOperatorEngineT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.additive-bank", domain="signal",
        summary=(
            "Prepared sinusoidal partial bank for harmonic, inharmonic, modal, "
            "doublet, and independently decaying additive voices."
        ),
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control; may allocate",
                   "process": "audio", "reset": "audio", "release": "audio note event"},
        state_model=(
            "Prepared voice/envelope tables, double phase accumulators, control-rate "
            "gain/frequency ramps, per-partial decay, and explicit float trig profile."
        ),
        seed_model="explicit xorshift seed for random retrigger phase and doublet jitter",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="voice table, note frequency, spectral envelopes, and note events",
        output_domain="bounded mono additive audio",
        units=["samples", "frames", "hertz", "cycles", "decibels", "milliseconds"],
        latency="zero", tail="shared release or longest configured partial decay",
        scheduling="sample-synchronous with 32-sample bounded control ramps",
        bindings=[binding(
            role="entrypoint", kind="cpp_type", include="pulp/signal/additive_bank.hpp",
            qualified_name="pulp::signal::AdditiveBankT<float>", target="Pulp::signal")],
        _link_probes=[{
            "role": "entrypoint", "binding": "pulp::signal::AdditiveBankT<float>",
            "operation": "member_call", "member": "reset", "arguments": ""
        }],
    ),
    capability(
        key="signal.fractional-delay", domain="signal",
        summary="Prepared causal fractional-delay history and line with Lagrange or Thiran interpolation.",
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control; may allocate bounded history",
                   "process": "audio", "reset": "audio", "release": "destruction off audio"},
        state_model="Prepared bounded circular history plus interpolation and first-order all-pass state.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio samples and causal fractional delay requests",
        output_domain="delayed interpolated audio or explicit status",
        units=["samples", "frames"],
        latency="zero processing overhead; requested delay is signal-path latency",
        tail="prepared delay history until overwritten or reset", scheduling="sample-synchronous",
        bindings=[
            binding(role="line", kind="cpp_type", include="pulp/signal/fractional_delay.hpp",
                    qualified_name="pulp::signal::FractionalDelayLineT<float>", target="Pulp::signal"),
            binding(role="history", kind="cpp_type", include="pulp/signal/fractional_delay.hpp",
                    qualified_name="pulp::signal::FractionalDelayHistoryT<float>", target="Pulp::signal"),
        ],
        _link_probes=[
            {"role": "line", "binding": "pulp::signal::FractionalDelayLineT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "history", "binding": "pulp::signal::FractionalDelayHistoryT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
        ],
    ),
    capability(
        key="signal.nlms-adaptive-filter", domain="signal",
        summary="Prepared bounded normalized least-mean-squares adaptive FIR filtering.",
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control; allocates fixed retained storage",
                   "process": "single audio writer", "reset": "single audio writer",
                   "release": "destruction off audio"},
        state_model=(
            "Prepared double-precision reference history and adaptive weights plus a "
            "three-slot single-writer/single-reader coefficient publication bank."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite primary/desired and reference audio samples",
        output_domain="adaptive FIR estimate, residual error, and bounded coefficient snapshot",
        units=["samples", "frames", "taps", "normalized step size", "linear amplitude"],
        latency="zero",
        tail="reference and coefficient history until reset",
        scheduling="sample-synchronous single writer; one concurrent bounded snapshot reader",
        bindings=[binding(
            role="entrypoint", kind="cpp_type",
            include="pulp/signal/nlms_adaptive_filter.hpp",
            qualified_name="pulp::signal::NlmsAdaptiveFilterT<float>",
            target="Pulp::signal",
        )],
        _link_probes=[{
            "role": "entrypoint",
            "binding": "pulp::signal::NlmsAdaptiveFilterT<float>",
            "operation": "member_call",
            "member": "prepare",
            "arguments": "48000.0, 8",
        }],
    ),
    capability(
        key="signal.commuted-string-excitation", domain="signal",
        summary=(
            "Fixed-capacity control-prepared body-IR convolution with immutable shared "
            "profiles and allocation-free independent per-voice cursors."
        ),
        rt_class="mixed",
        lifecycle={
            "construction": "control",
            "prepare": "control; bounded convolution and transactional profile publication",
            "process": "audio cursor next/render",
            "reset": "audio cursor trigger/retrigger/reset",
            "release": "none",
        },
        state_model=(
            "One fixed-capacity prepared sample array and retained length shared immutably, "
            "plus per-voice span, position, and active state."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain=(
            "finite non-aliasing base excitation and body impulse response whose full "
            "convolution fits the retained-sample capacity"
        ),
        output_domain=(
            "immutable finite body-shaped excitation samples and independent per-voice "
            "cursor streams that return zero after exhaustion"
        ),
        units=["samples", "frames", "linear amplitude"],
        latency="zero; the causal prepared excitation begins at the trigger sample",
        tail=(
            "exactly base samples plus body-IR samples minus one after trigger, bounded to "
            "16384 samples by the default profile"
        ),
        scheduling=(
            "prepare only while quiescent; profile storage must outlive cursors; one cursor "
            "per voice, sample- or block-synchronous"
        ),
        bindings=[
            binding(
                role="prepare_status", kind="cpp_type",
                include="pulp/signal/commuted_string_excitation.hpp",
                qualified_name="pulp::signal::CommutedStringExcitationPrepareStatus",
                target="Pulp::signal",
            ),
            binding(
                role="profile", kind="cpp_type",
                include="pulp/signal/commuted_string_excitation.hpp",
                qualified_name="pulp::signal::CommutedStringExcitationProfileT<float>",
                target="Pulp::signal",
            ),
            binding(
                role="cursor", kind="cpp_type",
                include="pulp/signal/commuted_string_excitation.hpp",
                qualified_name="pulp::signal::CommutedStringExcitationCursorT<float>",
                target="Pulp::signal",
            ),
        ],
        _link_probes=[
            {
                "role": "prepare_status",
                "binding": "pulp::signal::CommutedStringExcitationPrepareStatus",
                "operation": "construct",
                "arguments": "pulp::signal::CommutedStringExcitationPrepareStatus::ok",
            },
            {
                "role": "profile",
                "binding": "pulp::signal::CommutedStringExcitationProfileT<float>",
                "operation": "member_call",
                "member": "prepare",
                "arguments": (
                    "[](){ static constexpr float x[]{1.0f}; return "
                    "std::span<const float>{x}; }(), [](){ static constexpr float h[]{1.0f}; "
                    "return std::span<const float>{h}; }()"
                ),
            },
            {
                "role": "cursor",
                "binding": "pulp::signal::CommutedStringExcitationCursorT<float>",
                "operation": "member_call",
                "member": "next",
                "arguments": "",
            },
        ],
    ),
    capability(
        key="signal.particle-percussion", domain="signal",
        summary=(
            "Deterministic depleted-energy particle collisions and prepared resonant "
            "percussion voices."
        ),
        rt_class="mixed",
        lifecycle={"construction": "control",
                   "prepare": "control; voice preparation may allocate retained modal storage",
                   "process": "audio", "reset": "audio",
                   "release": "destruction off audio"},
        state_model=(
            "Fixed seeded collision, jitter, and routing generators plus collision energy, "
            "resonator state, and prepared five-mode modal storage."
        ),
        seed_model="public uint64 seed with independently purpose-derived streams",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="normalized excitation and bounded collision, decay, and body-model controls",
        output_domain="collision events or mono particle-percussion audio",
        units=["samples", "hertz", "milliseconds", "normalized energy", "linear amplitude"],
        latency="zero",
        tail=("finite collision settling plus the longest configured resonator or modal decay "
              "when sustain_floor is positive; unbounded and reported as -1 when it is zero"),
        scheduling="sample-synchronous after control-side preparation and model configuration",
        bindings=[
            binding(
                role="collision_exciter", kind="cpp_type",
                include="pulp/signal/particle_collision_exciter.hpp",
                qualified_name="pulp::signal::ParticleCollisionExciterT<float>",
                target="Pulp::signal",
            ),
            binding(
                role="voice", kind="cpp_type",
                include="pulp/signal/particle_percussion_voice.hpp",
                qualified_name="pulp::signal::ParticlePercussionVoiceT<float>",
                target="Pulp::signal",
            ),
        ],
        _link_probes=[
            {"role": "collision_exciter",
             "binding": "pulp::signal::ParticleCollisionExciterT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "voice", "binding": "pulp::signal::ParticlePercussionVoiceT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
        ],
    ),
    capability(
        key="signal.drum-tom-voice", domain="signal",
        summary=(
            "Deterministic synthesized tom voice with an idle-only measured ladder-math opt-in."
        ),
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control",
                   "process": "audio", "reset": "audio",
                   "release": "destruction off audio"},
        state_model=(
            "Pitch and amplitude envelopes, deterministic noise, a four-stage noise ladder, "
            "independent lo-fi paths, output-stage state, and an idle-published ladder profile."
        ),
        seed_model="fixed deterministic per-voice noise seed",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="velocity-triggered mono tom synthesis with bounded public controls",
        output_domain="finite mono percussion audio",
        units=["samples", "hertz", "milliseconds", "linear amplitude"],
        latency="selected output-stage oversampling latency",
        tail="finite configured envelopes, ladder state, lo-fi state, and output-stage tail",
        scheduling="sample-continuous; ladder profile publishes only while idle",
        bindings=[
            binding(
                role="voice", kind="cpp_type", include="pulp/signal/drum/tom.hpp",
                qualified_name="pulp::signal::drum::TomVoice", target="Pulp::signal",
            ),
            binding(
                role="ladder_profile", kind="cpp_type", include="pulp/signal/drum/tom.hpp",
                qualified_name="pulp::signal::drum::TomVoice::LadderMathProfile",
                target="Pulp::signal",
            ),
            binding(
                role="set_ladder_profile", kind="cpp_function",
                include="pulp/signal/drum/tom.hpp",
                qualified_name="pulp::signal::drum::TomVoice::set_ladder_math_profile",
                target="Pulp::signal",
                address_expression=(
                    "static_cast<bool (pulp::signal::drum::TomVoice::*)("
                    "pulp::signal::drum::TomVoice::LadderMathProfile) noexcept>("
                    "&pulp::signal::drum::TomVoice::set_ladder_math_profile)"
                ),
            ),
            binding(
                role="get_ladder_profile", kind="cpp_function",
                include="pulp/signal/drum/tom.hpp",
                qualified_name="pulp::signal::drum::TomVoice::ladder_math_profile",
                target="Pulp::signal",
                address_expression=(
                    "static_cast<pulp::signal::drum::TomVoice::LadderMathProfile "
                    "(pulp::signal::drum::TomVoice::*)() const noexcept>("
                    "&pulp::signal::drum::TomVoice::ladder_math_profile)"
                ),
            ),
        ],
        _link_probes=[
            {"role": "voice", "binding": "pulp::signal::drum::TomVoice",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "ladder_profile",
             "binding": "pulp::signal::drum::TomVoice::LadderMathProfile",
             "operation": "construct", "arguments": (
                 "pulp::signal::drum::TomVoice::LadderMathProfile::reference")},
            {"role": "set_ladder_profile",
             "binding": "pulp::signal::drum::TomVoice::set_ladder_math_profile",
             "operation": "member_function_call",
             "object": "pulp::signal::drum::TomVoice{}",
             "arguments": (
                 "pulp::signal::drum::TomVoice::LadderMathProfile::realtime_efficient")},
            {"role": "get_ladder_profile",
             "binding": "pulp::signal::drum::TomVoice::ladder_math_profile",
             "operation": "member_function_call",
             "object": "pulp::signal::drum::TomVoice{}", "arguments": ""},
        ],
    ),
    capability(
        key="signal.waveguide-primitives", domain="signal",
        summary=(
            "Prepared bidirectional waveguide rails, passive reflection boundaries, and "
            "fixed-capacity pressure-wave scattering junctions."
        ),
        rt_class="mixed",
        lifecycle={"construction": "control",
                   "prepare": "control; line preparation allocates bounded retained history",
                   "process": "audio", "reset": "audio",
                   "release": "destruction off audio"},
        state_model=(
            "Two prepared double-precision traveling-wave histories and a smoothed length, "
            "one-pole boundary state, and fixed-capacity impedance plus prior-output state."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain=(
            "finite traveling pressure waves, bounded fractional line lengths, passive "
            "reflection controls, and two to four positive impedance ratios"
        ),
        output_domain="delayed, reflected, or losslessly scattered traveling pressure waves",
        units=["samples", "seconds", "linear reflection gain", "dimensionless impedance"],
        latency=(
            "current smoothed one-way line length (target reported separately); reflection "
            "and junction operations add zero samples, and two-phase boundary composition "
            "adds no hidden sample"
        ),
        tail="prepared line history plus passive one-pole boundary decay until reset",
        scheduling=(
            "sample-synchronous; feedback networks read every line output, compute all "
            "boundaries, then push every line input in the same frame"
        ),
        bindings=[
            binding(
                role="line", kind="cpp_type",
                include="pulp/signal/waveguide_line.hpp",
                qualified_name="pulp::signal::WaveguideLineT<float>",
                target="Pulp::signal",
            ),
            binding(
                role="reflection", kind="cpp_type",
                include="pulp/signal/waveguide_reflection_filter.hpp",
                qualified_name="pulp::signal::WaveguideReflectionFilterT<float>",
                target="Pulp::signal",
            ),
            binding(
                role="junction", kind="cpp_type",
                include="pulp/signal/waveguide_junction.hpp",
                qualified_name="pulp::signal::WaveguideJunctionT<float, 4>",
                target="Pulp::signal",
            ),
        ],
        _link_probes=[
            {"role": "line", "binding": "pulp::signal::WaveguideLineT<float>",
             "operation": "member_call", "member": "prepare",
             "arguments": "48000.0, 0.05"},
            {"role": "reflection",
             "binding": "pulp::signal::WaveguideReflectionFilterT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "junction", "binding": "pulp::signal::WaveguideJunctionT<float, 4>",
             "operation": "member_call", "member": "reset", "arguments": ""},
        ],
    ),
    capability(
        key="signal.reed-waveguide-loop", domain="signal",
        summary=(
            "Bounded explicit single-reed excitation and a fixed-topology bore owner with "
            "whole-loop 1x/2x/4x oversampling."
        ),
        rt_class="mixed",
        lifecycle={"construction": "control",
                   "prepare": "control; allocates bounded line and oversampler storage",
                   "process": "audio", "reset": "control; clears prepared line history",
                   "release": "destruction off audio"},
        state_model=(
            "Memoryless normalized reed valve plus owned linear-phase oversampler, "
            "bidirectional bore histories, retuning glide, and passive bell boundary state."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain=(
            "normalized finite mouth pressure, physical one-way seconds, bounded reed "
            "controls, base-rate bell controls, and oversampling factor 1, 2, or 4"
        ),
        output_domain="finite pressure wave arriving at the bell before reflection",
        units=["samples", "seconds", "normalized pressure", "oversampling factor"],
        latency="linear-phase oversampler base-rate delay; bore length is resonator state",
        tail="unbounded while the driven feedback loop sustains; reported as -1",
        scheduling=(
            "sample-synchronous; every reed boundary, bell boundary, and bidirectional "
            "line advance executes once per oversampled callback"
        ),
        bindings=[
            binding(
                role="reed_exciter", kind="cpp_type",
                include="pulp/signal/waveguide_reed_exciter.hpp",
                qualified_name="pulp::signal::ReedExciterT<float>",
                target="Pulp::signal",
            ),
            binding(
                role="whole_loop", kind="cpp_type",
                include="pulp/signal/reed_waveguide_loop.hpp",
                qualified_name="pulp::signal::ReedWaveguideLoopT<float>",
                target="Pulp::signal",
            ),
        ],
        _link_probes=[
            {"role": "reed_exciter", "binding": "pulp::signal::ReedExciterT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "whole_loop", "binding": "pulp::signal::ReedWaveguideLoopT<float>",
             "operation": "member_call", "member": "prepare",
             "arguments": "48000.0, 0.05, 2"},
        ],
    ),
    capability(
        key="signal.beat-repeat-kernel", domain="signal",
        summary=(
            "Tempo-map-quantized exact dry-history capture with bounded repeat, gate, "
            "reverse/alternate playback, and direct trigger/stop/seek controls; pitch excluded."
        ),
        contract_version={"major": 2, "minor": 0},
        rt_class="mixed",
        lifecycle={"construction": "control",
                   "prepare": "control; binds sample rate and allocates one rolling-history/capture owner plus bounded transition scratch",
                   "process": "audio", "reset": "audio",
                   "release": "snapshot/restore and destruction off audio"},
        state_model=(
            "One FreezeLoopSampler dry-history/capture owner, pending compiled grid edge, "
            "prepared RationalRate, active loop phase/direction/gate, continuity cursor, "
            "and bounded transition state."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "input"},
        input_domain=(
            "finite planar dry audio, immutable CompiledTempoMap matching the prepared "
            "RationalRate, canonical BeatDivision, requested sample, contiguous block "
            "positions, and direct controls"
        ),
        output_domain="dry passthrough or repeated immutable captured audio",
        units=["samples", "frames", "canonical ticks", "normalized gate duty"],
        latency="zero",
        tail="configured bounded transition sample count",
        scheduling=(
            "strictly next canonical division edge; captures [edge-N, edge) before writing "
            "the edge dry sample; explicit or detected transport discontinuity resets the "
            "pending arm, active loop, transitions, and rolling history"
        ),
        bindings=[
            binding(
                role="kernel", kind="cpp_type",
                include="pulp/signal/beat_repeat_kernel.hpp",
                qualified_name="pulp::signal::BeatRepeatKernelT<float>",
                target="Pulp::signal",
            ),
        ],
        _link_probes=[
            {"role": "kernel", "binding": "pulp::signal::BeatRepeatKernelT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
        ],
    ),
    capability(
        key="signal.nonlinear-shaping", domain="signal",
        summary="Antialiased multistage wavefolding, Chebyshev harmonic shaping, and ring modulation.",
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control; may allocate oversampler storage",
                   "process": "audio", "reset": "audio", "release": "destruction off audio"},
        state_model="Oversampler state plus fixed shaper stages, DC policy, harmonics, and carrier state.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio and shaping, alias-policy, harmonic, or carrier controls",
        output_domain="nonlinearly shaped audio",
        units=["samples", "hertz", "normalized amplitude", "oversampling factor"],
        latency="reported by alias policy", tail="twice FIR latency or infinite for nonzero DC output",
        scheduling="sample-synchronous",
        bindings=[
            binding(role="wavefolder", kind="cpp_type", include="pulp/signal/nonlinear_shaping.hpp",
                    qualified_name="pulp::signal::MultistageWavefolderT<float>", target="Pulp::signal"),
            binding(role="chebyshev", kind="cpp_type", include="pulp/signal/nonlinear_shaping.hpp",
                    qualified_name="pulp::signal::ChebyshevHarmonicShaperT<float>", target="Pulp::signal"),
            binding(role="ring", kind="cpp_type", include="pulp/signal/nonlinear_shaping.hpp",
                    qualified_name="pulp::signal::NonlinearRingModulatorT<float>", target="Pulp::signal"),
        ],
        _link_probes=[
            {"role": role, "binding": name, "operation": "member_call", "member": "reset", "arguments": ""}
            for role, name in [
                ("wavefolder", "pulp::signal::MultistageWavefolderT<float>"),
                ("chebyshev", "pulp::signal::ChebyshevHarmonicShaperT<float>"),
                ("ring", "pulp::signal::NonlinearRingModulatorT<float>"),
            ]
        ],
    ),
    capability(
        key="signal.scope-capture", domain="signal",
        summary="Fixed-capacity triggered waveform capture with pretrigger and holdoff.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control configuration",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed pretrigger ring plus armed, triggered, holdoff, and capture state.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio samples and trigger, pretrigger, holdoff, and capture policy",
        output_domain="fixed-capacity captured waveform frame",
        units=["samples", "frames", "normalized amplitude"],
        latency="zero audio-path latency; capture readiness is separate",
        tail="none", scheduling="sample-synchronous trigger observation",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/scope_capture.hpp",
                         qualified_name="pulp::signal::ScopeCaptureT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::ScopeCaptureT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.spectrum-trace", domain="signal",
        summary="Fixed-capacity FFT-bin aggregation, smoothing, weighting, and peak-hold trace.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control configuration",
                   "process": "audio analysis", "reset": "audio", "release": "none"},
        state_model="Fixed trace, smoothing, weighting, and peak-hold arrays without FFT ownership.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite FFT magnitude bins and display-band configuration",
        output_domain="conditioned spectrum trace bands",
        units=["bins", "hertz", "decibels", "frames"],
        latency="zero algorithmic", tail="smoothing and peak state until reset",
        scheduling="one update per supplied spectrum frame",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/spectrum_trace.hpp",
                         qualified_name="pulp::signal::SpectrumTraceT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::SpectrumTraceT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.six-band-eq", domain="signal",
        summary="Fixed six-band stereo equalizer with atomic parameter updates and bounded transitions.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control coefficient design",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed per-channel six-band biquad banks plus optional transition bank state.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio plus six plain-domain frequency, gain, and Q controls",
        output_domain="equalized audio", units=["samples", "hertz", "decibels", "Q"],
        latency="zero", tail="recursive IIR decay", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/six_band_eq.hpp",
                         qualified_name="pulp::signal::SixBandEqT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::SixBandEqT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.fir-design", domain="signal",
        summary=(
            "Offline weighted least-squares design of bounded real Type I-IV linear-phase FIRs "
            "from sampled frequency targets."
        ),
        rt_class="offline",
        lifecycle={"construction": "control", "prepare": "offline design; may allocate bounded workspace",
                   "process": "offline design request", "reset": "none",
                   "release": "destruction off audio"},
        state_model=(
            "Bounded sampled targets, pivoted QR workspace, and returned coefficients, residuals, "
            "rank, and conditioning diagnostics."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "not_applicable",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite weighted frequency/amplitude samples in [0, pi] and a bounded tap/type specification",
        output_domain="real linear-phase FIR coefficients and weighted fit diagnostics",
        units=["radians per sample", "taps", "linear amplitude", "weighted RMS error"],
        latency="offline whole-design solve", tail="none", scheduling="offline request",
        bindings=[binding(
            role="designer", kind="cpp_function", include="pulp/signal/fir_design.hpp",
            qualified_name="pulp::signal::design_fir_least_squares",
            target="Pulp::signal",
            address_expression=(
                "static_cast<pulp::signal::FirLeastSquaresResult (*)"
                "(std::span<const pulp::signal::FirDesignPoint>, "
                "const pulp::signal::FirLeastSquaresOptions&)>("
                "&pulp::signal::design_fir_least_squares)"
            ),
        )],
        _link_probes=[{
            "role": "designer", "binding": "pulp::signal::design_fir_least_squares",
            "operation": "function_call",
            "arguments": "std::span<const pulp::signal::FirDesignPoint>{}, pulp::signal::FirLeastSquaresOptions{}",
        }],
    ),
    capability(
        key="signal.fir-equiripple-design", domain="signal",
        summary=(
            "Offline weighted-minimax (Parks-McClellan Remez exchange) design of bounded real "
            "Type I-IV linear-phase FIRs from band requirements."
        ),
        rt_class="offline",
        lifecycle={"construction": "control", "prepare": "offline design; may allocate bounded workspace",
                   "process": "offline design request", "reset": "none",
                   "release": "destruction off audio"},
        state_model=(
            "Bounded band requirements, a dense exchange grid, the alternation set, and returned "
            "coefficients, per-band ripple, extremal frequencies, and iteration count."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "not_applicable",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain=(
            "ascending disjoint bands in [0, pi] with signed amplitude and positive weight, plus a "
            "bounded tap/type specification and iteration budget"
        ),
        output_domain=(
            "real linear-phase FIR coefficients, achieved per-band ripple, the alternation set, and "
            "the equalized minimax error"
        ),
        units=["radians per sample", "taps", "linear amplitude", "weighted minimax error"],
        latency="offline whole-design exchange", tail="none", scheduling="offline request",
        bindings=[binding(
            role="designer", kind="cpp_function", include="pulp/signal/fir_design.hpp",
            qualified_name="pulp::signal::design_fir_equiripple",
            target="Pulp::signal",
            address_expression=(
                "static_cast<pulp::signal::FirEquirippleResult (*)"
                "(std::span<const pulp::signal::FirEquirippleBand>, "
                "const pulp::signal::FirEquirippleOptions&)>("
                "&pulp::signal::design_fir_equiripple)"
            ),
        )],
        _link_probes=[{
            "role": "designer", "binding": "pulp::signal::design_fir_equiripple",
            "operation": "function_call",
            "arguments": "std::span<const pulp::signal::FirEquirippleBand>{}, pulp::signal::FirEquirippleOptions{}",
        }],
    ),
    capability(
        key="signal.minimum-phase-fir", domain="signal",
        summary=(
            "Offline cepstral minimum-phase FIR reconstruction from bounded one-sided "
            "magnitude bins."
        ),
        rt_class="offline",
        lifecycle={"construction": "none", "prepare": "none",
                   "process": "offline reconstruction; may allocate bounded workspace",
                   "reset": "none", "release": "returned vectors destroyed off audio"},
        state_model=(
            "Stateless reconstruction over a bounded radix-2 work spectrum, returning owned "
            "coefficients, measured magnitudes, and per-bin errors."
        ),
        seed_model="none",
        # Real-to-complex FFT round trips and a complex exponential accumulate
        # rounding, so equality holds only within a tolerance, unlike the
        # pivoted-QR linear-phase designer's bit-exact promise.
        determinism={"repeatability": "tolerance_bounded", "block_partition": "not_applicable",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain=(
            "finite nonnegative one-sided magnitude bins from DC through Nyquist for a bounded "
            "radix-2 FFT size"
        ),
        output_domain=(
            "real causal minimum-phase FIR coefficients with measured magnitude and error "
            "diagnostics"
        ),
        units=["linear magnitude", "coefficients", "FFT bins", "bytes"],
        latency="offline whole-reconstruction transform", tail="none",
        scheduling="offline request",
        bindings=[binding(
            role="reconstructor", kind="cpp_function", include="pulp/signal/fir_design.hpp",
            qualified_name="pulp::signal::reconstruct_minimum_phase_fir",
            target="Pulp::signal",
            address_expression=(
                "static_cast<pulp::signal::MinimumPhaseFirResult (*)"
                "(std::span<const double>, "
                "const pulp::signal::MinimumPhaseFirOptions&)>("
                "&pulp::signal::reconstruct_minimum_phase_fir)"
            ),
        )],
        _link_probes=[{
            "role": "reconstructor", "binding": "pulp::signal::reconstruct_minimum_phase_fir",
            "operation": "function_call",
            "arguments": "std::span<const double>{}, pulp::signal::MinimumPhaseFirOptions{}",
        }],
    ),
    capability(
        key="signal.source-filter-analysis", domain="signal",
        summary="Prepared offline cepstral spectral-envelope and linear-predictive analysis.",
        rt_class="offline",
        lifecycle={"construction": "control", "prepare": "offline; may allocate bounded storage",
                   "process": "offline allocation-free after prepare",
                   "reset": "reprepare or next analysis transaction",
                   "release": "destruction off audio"},
        state_model="Bounded FFT, scratch, coefficient, and model storage with transactional publication.",
        seed_model="none",
        determinism={"repeatability": "tolerance_bounded", "block_partition": "not_applicable",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="log-magnitude frames or finite time-domain samples",
        output_domain="cepstral envelope or linear-predictive model",
        units=["bins", "samples", "normalized coefficients", "power"],
        latency="offline whole-frame analysis", tail="none", scheduling="offline request",
        bindings=[
            binding(role="cepstral", kind="cpp_type", include="pulp/signal/source_filter_analysis.hpp",
                    qualified_name="pulp::signal::CepstralEnvelopeAnalyzerT<float>", target="Pulp::signal"),
            binding(role="lpc", kind="cpp_type", include="pulp/signal/source_filter_analysis.hpp",
                    qualified_name="pulp::signal::LpcAnalyzerT<float>", target="Pulp::signal"),
        ],
        _link_probes=[
            {"role": "cepstral", "binding": "pulp::signal::CepstralEnvelopeAnalyzerT<float>",
             "operation": "construct", "arguments": ""},
            {"role": "lpc", "binding": "pulp::signal::LpcAnalyzerT<float>",
             "operation": "construct", "arguments": ""},
        ],
    ),
    capability(
        key="signal.unison-voice-primitives", domain="signal",
        summary="Deterministic unison voice layout and PolyBLEP supersaw oscillator bank.",
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control configure and prepare",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed deterministic layout parameters and bounded oscillator array.",
        seed_model="public seed and note-instance identity",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="note frequency, unison specification, seed, and absolute frame",
        output_domain="stereo unison audio and per-child layout parameters",
        units=["samples", "hertz", "cents", "frames", "pan", "linear gain"],
        latency="zero", tail="continuous while voice is active", scheduling="absolute-frame audio",
        bindings=[
            binding(role="layout", kind="cpp_type", include="pulp/signal/unison.hpp",
                    qualified_name="pulp::signal::UnisonLayout<>", target="Pulp::signal"),
            binding(role="supersaw", kind="cpp_type", include="pulp/signal/supersaw.hpp",
                    qualified_name="pulp::signal::SupersawT<float>", target="Pulp::signal"),
        ],
        _link_probes=[
            {"role": "layout", "binding": "pulp::signal::UnisonLayout<>",
             "operation": "member_call", "member": "configure",
             "arguments": "pulp::signal::UnisonSpec{}"},
            {"role": "supersaw", "binding": "pulp::signal::SupersawT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
        ],
    ),
    capability(
        key="signal.true-peak-limiter", domain="signal",
        summary="Prepared intersample true-peak limiter with explicit lookahead and channel linking.",
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control; may allocate detector and delay storage",
                   "process": "audio", "reset": "audio", "release": "destruction off audio"},
        state_model="Prepared intersample detector, scheduling horizon, lookahead delay, and gain state.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite interleaved audio, ceiling, lookahead, release, and channel-link policy",
        output_domain="true-peak-limited audio and gain-reduction telemetry",
        units=["samples", "frames", "decibels true peak", "milliseconds"],
        latency="detector latency plus scheduling horizon plus user lookahead",
        tail="exact latency_samples", scheduling="sample-synchronous lookahead",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/true_peak_limiter.hpp",
                         qualified_name="pulp::signal::TruePeakLimiterT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::TruePeakLimiterT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.dynamics-envelope-contract", domain="signal",
        summary="Canonical mono/stereo peak or RMS envelope followers and gain-reduction vocabulary.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control prepare and setters",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed attack-release detector state and canonical scalar gain-reduction value.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="signed audio samples and attack, release, detector, and stereo-link policy",
        output_domain="mono or stereo envelopes and non-negative attenuation magnitude",
        units=["samples", "milliseconds", "decibels", "normalized link"],
        latency="zero", tail="recursive envelope decay until reset", scheduling="sample-synchronous",
        bindings=[
            binding(role="mono", kind="cpp_type", include="pulp/signal/dynamics_contract.hpp",
                    qualified_name="pulp::signal::EnvelopeFollowerT<float>", target="Pulp::signal"),
            binding(role="stereo", kind="cpp_type", include="pulp/signal/dynamics_contract.hpp",
                    qualified_name="pulp::signal::StereoEnvelopeFollowerT<float>", target="Pulp::signal"),
        ],
        _link_probes=[
            {"role": "mono", "binding": "pulp::signal::EnvelopeFollowerT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "stereo", "binding": "pulp::signal::StereoEnvelopeFollowerT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
        ],
    ),
    capability(
        key="signal.linkwitz-riley-crossover", domain="signal",
        summary="Fixed-capacity multi-band Linkwitz-Riley crossover with bounded realtime retuning.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control prepare and bounded sweep configuration",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed cascaded crossover and sweep banks with recursive filter state.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio, ordered crossover frequencies, band count, and transition samples",
        output_domain="phase-aligned crossover bands",
        units=["samples", "hertz", "bands", "frames"],
        latency="zero", tail="recursive IIR decay", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/linkwitz_riley.hpp",
                         qualified_name="pulp::signal::LinkwitzRileyCrossoverT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::LinkwitzRileyCrossoverT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.sub-oscillator", domain="signal",
        summary="Parent-phase-locked one- or two-octave divider with square or sine output.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "none", "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed parent-cycle divider state and waveform selection.", seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant", "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="normalized parent phase and explicit parent-cycle edges", output_domain="normalized sub-octave waveform",
        units=["cycles", "octaves", "normalized amplitude"], latency="zero", tail="none", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/sub_oscillator.hpp",
            qualified_name="pulp::signal::SubOscillatorT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::SubOscillatorT<float>", "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.bandlimited-impulse-train", domain="signal",
        summary="Discrete-summation band-limited impulse train with Nyquist-bounded harmonics.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control", "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed scalar phase, frequency, sample-rate, and harmonic-count state.", seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant", "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite sample rate, positive sub-Nyquist frequency, and normalized phase", output_domain="normalized band-limited impulse train",
        units=["hertz", "cycles", "harmonic count", "normalized amplitude"], latency="zero", tail="none", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/blit_oscillator.hpp",
            qualified_name="pulp::signal::BlitOscillatorT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::BlitOscillatorT<float>", "operation": "member_call", "member": "prepare", "arguments": "48000.0f"}],
    ),
    capability(
        key="signal.multi-channel-meter", domain="signal",
        contract_version={"major": 1, "minor": 1},
        summary="Fixed-storage peak, RMS, loudness, correlation, and clip metering for up to 16 channels.",
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control", "process": "audio",
                   "reset": "audio", "release": "none"},
        state_model="Fixed peak, RMS, K-weighted loudness, correlation, and clip accumulators.",
        seed_model="none",
        determinism={"repeatability": "tolerance_bounded", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite planar audio, channel count, roles, and sample rate",
        output_domain="lock-free multi-channel meter snapshot",
        units=["samples", "frames", "decibels full scale", "LUFS", "correlation"],
        latency="measurement-window readiness; no audio-path delay",
        tail="measurement history until reset", scheduling="block accumulation and snapshot",
        bindings=[
            binding(role="entrypoint", kind="cpp_type", include="pulp/signal/multi_channel_meter.hpp",
                    qualified_name="pulp::signal::MultiChannelMeterT<float>", target="Pulp::signal"),
            binding(role="loudness_support", kind="cpp_type", include="pulp/signal/multi_channel_meter.hpp",
                    qualified_name="pulp::signal::MultiChannelMeterT<float>", target="Pulp::signal"),
        ],
        _link_probes=[
            {"role": "entrypoint", "binding": "pulp::signal::MultiChannelMeterT<float>",
             "operation": "member_call", "member": "reset", "arguments": ""},
            {"role": "loudness_support", "binding": "pulp::signal::MultiChannelMeterT<float>",
             "operation": "member_call", "member": "loudness_supported", "arguments": ""},
        ],
    ),
    capability(
        key="signal.transient-designer", domain="signal",
        summary="Zero-latency attack and sustain shaping from independent peak envelopes.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed fast and slow peak-envelope state plus contrast and gain telemetry.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite mono audio and attack, sustain, fast, and slow envelope controls",
        output_domain="transient-shaped mono audio plus contrast and gain telemetry",
        units=["samples", "milliseconds", "decibels", "normalized contrast"],
        latency="zero", tail="detector history until reset", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/transient_designer.hpp",
                         qualified_name="pulp::signal::TransientDesignerT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::TransientDesignerT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.headphone-crossfeed", domain="signal",
        summary="Bounded delayed and low-pass-filtered stereo headphone crossfeed.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed stereo delay arrays, one-pole filter state, and derived mix controls.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite stereo audio plus amount, delay, cutoff, and enable controls",
        output_domain="speaker-like crossfed stereo audio",
        units=["samples", "milliseconds", "hertz", "linear gain", "normalized amount"],
        latency="zero direct-path algorithmic latency",
        tail="asymptotic one-pole decay while crossfeed is active",
        scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/headphone_crossfeed.hpp",
                         qualified_name="pulp::signal::HeadphoneCrossfeedT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::HeadphoneCrossfeedT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.spectral-band-mask", domain="signal",
        contract_version={"major": 1, "minor": 1},
        summary=(
            "Fixed-capacity zoomable band layouts compiled into allocation-free "
            "complex-spectrum gain masks with discrete-bin resolution reports."
        ),
        rt_class="mixed",
        lifecycle={
            "construction": "control",
            "prepare": "control-side immutable mask compilation",
            "process": "audio spectral-frame owner",
            "reset": "none",
            "release": "none",
        },
        state_model=(
            "Fixed 64-slot finite-gain and categorical-mute layout plus a fixed "
            "8193-bin compiled gain table."
        ),
        seed_model="none",
        determinism={"repeatability": "tolerance_bounded", "block_partition": "not_applicable",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain=(
            "finite linear or logarithmic band layouts, prepared FFT geometry, and "
            "coherent channel groups of one-sided complex spectra"
        ),
        output_domain="immutable gain tables and in-place masked complex spectra",
        units=["bins", "channels", "frames", "hertz", "decibels", "linear gain"],
        latency="zero additional frame-domain latency",
        tail="none",
        scheduling="control-side table compilation then one supplied spectral frame per apply call",
        bindings=[
            binding(role="layout", kind="cpp_type",
                    include="pulp/signal/spectral_band_mask.hpp",
                    qualified_name="pulp::signal::SpectralBandLayoutT<float>",
                    target="Pulp::signal"),
            binding(role="table", kind="cpp_type",
                    include="pulp/signal/spectral_band_mask.hpp",
                    qualified_name="pulp::signal::SpectralMaskTableT<float>",
                    target="Pulp::signal"),
            binding(role="resolution", kind="cpp_type",
                    include="pulp/signal/spectral_band_mask.hpp",
                    qualified_name="pulp::signal::SpectralBandResolutionT<float>",
                    target="Pulp::signal"),
            binding(role="analyze_resolution", kind="cpp_function",
                    include="pulp/signal/spectral_band_mask.hpp",
                    qualified_name="pulp::signal::analyze_spectral_band_resolution<float>",
                    target="Pulp::signal",
                    address_expression=(
                        "static_cast<bool (*)(const pulp::signal::SpectralBandLayoutT<float>&, "
                        "int, float, pulp::signal::SpectralBandResolutionT<float>&) noexcept>("
                        "&pulp::signal::analyze_spectral_band_resolution<float>)"
                    )),
            binding(role="compile", kind="cpp_function",
                    include="pulp/signal/spectral_band_mask.hpp",
                    qualified_name="pulp::signal::build_spectral_mask<float>",
                    target="Pulp::signal",
                    address_expression=(
                        "static_cast<bool (*)(const pulp::signal::SpectralBandLayoutT<float>&, "
                        "int, float, pulp::signal::SpectralMaskTableT<float>&) noexcept>("
                        "&pulp::signal::build_spectral_mask<float>)"
                    )),
            binding(role="apply", kind="cpp_function",
                    include="pulp/signal/spectral_band_mask.hpp",
                    qualified_name="pulp::signal::apply_spectral_mask<float>",
                    target="Pulp::signal",
                    address_expression=(
                        "static_cast<bool (*)(std::complex<float>* const*, int, int, "
                        "const pulp::signal::SpectralMaskTableT<float>&) noexcept>("
                        "&pulp::signal::apply_spectral_mask<float>)"
                    )),
        ],
        _link_probes=[
            {"role": "layout", "binding": "pulp::signal::SpectralBandLayoutT<float>",
             "operation": "construct", "arguments": ""},
            {"role": "table", "binding": "pulp::signal::SpectralMaskTableT<float>",
             "operation": "construct", "arguments": ""},
            {"role": "resolution",
             "binding": "pulp::signal::SpectralBandResolutionT<float>",
             "operation": "construct", "arguments": ""},
            {"role": "analyze_resolution",
             "binding": "pulp::signal::analyze_spectral_band_resolution<float>",
             "operation": "function_call", "arguments": (
                 "pulp::signal::SpectralBandLayoutT<float>{}, 1024, 48000.0f, "
                 "[]() -> pulp::signal::SpectralBandResolutionT<float>& { "
                 "static pulp::signal::SpectralBandResolutionT<float> report; "
                 "return report; }()"
             )},
            {"role": "compile", "binding": "pulp::signal::build_spectral_mask<float>",
             "operation": "function_call", "arguments": (
                 "pulp::signal::SpectralBandLayoutT<float>{}, 1024, 48000.0f, "
                 "[]() -> pulp::signal::SpectralMaskTableT<float>& { "
                 "static pulp::signal::SpectralMaskTableT<float> table; return table; }()"
             )},
            {"role": "apply", "binding": "pulp::signal::apply_spectral_mask<float>",
             "operation": "function_call", "arguments": (
                 "nullptr, 0, 0, pulp::signal::SpectralMaskTableT<float>{}"
             )},
        ],
    ),
    capability(
        key="signal.spectral-mask-processor", domain="signal",
        summary=(
            "Streaming WOLA spectral masking with race-free frame-boundary publication, "
            "mask interpolation, latency-aligned dry/wet mixing, and optional "
            "time-domain wet-source and frame-domain pre-mask source stages."
        ),
        rt_class="mixed",
        lifecycle={
            "construction": "control",
            "prepare": "control; allocates bounded STFT and dry-delay storage",
            "process": "audio; control publishes through latest-value SPSC handoff",
            "reset": "audio",
            "release": "destruction off audio",
        },
        state_model=(
            "Prepared spectral frame engine, three-slot immutable mask-table handoff, "
            "fixed current/target interpolation curves, and latency-aligned dry delay."
        ),
        seed_model="none",
        determinism={"repeatability": "tolerance_bounded", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain=(
            "finite planar audio or coherent complex frame groups plus compiled "
            "spectral band layouts or mask tables"
        ),
        output_domain=(
            "phase- and channel-coherent masked audio or frames with categorical exact mute"
        ),
        units=["samples", "frames", "bins", "channels", "hertz", "decibels",
               "linear gain", "mix ratio"],
        latency="exact fixed spectral-frame engine latency",
        tail="conservative fixed engine latency plus one frame length",
        scheduling=(
            "streaming overlap-add with latest-table adoption and interpolation only "
            "at frame boundaries"
        ),
        bindings=[
            binding(
                role="entrypoint", kind="cpp_type",
                include="pulp/signal/spectral_mask_processor.hpp",
                qualified_name="pulp::signal::SpectralMaskProcessorT<float>",
                target="Pulp::signal",
            ),
            binding(
                role="config", kind="cpp_type",
                include="pulp/signal/spectral_mask_processor.hpp",
                qualified_name="pulp::signal::SpectralMaskProcessorConfigT<float>",
                target="Pulp::signal",
            ),
        ],
        _link_probes=[
            {
                "role": "entrypoint",
                "binding": "pulp::signal::SpectralMaskProcessorT<float>",
                "operation": "member_call", "member": "reset", "arguments": "",
            },
            {
                "role": "config",
                "binding": "pulp::signal::SpectralMaskProcessorConfigT<float>",
                "operation": "construct", "arguments": "",
            },
        ],
    ),
    capability(
        key="signal.spectral-gate", domain="signal",
        summary="Allocation-free scalar or per-bin gating of caller-owned complex spectra.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "none",
                   "process": "audio", "reset": "none", "release": "none"},
        state_model="Fixed scalar threshold only; spectral frames and optional curves are caller-owned.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "not_applicable",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite coherent channel groups of one-sided complex spectra and thresholds",
        output_domain="in-place gated complex spectra",
        units=["bins", "channels", "linear magnitude"],
        latency="zero frame-domain latency", tail="none", scheduling="one supplied spectral frame",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/spectral_gate_blur.hpp",
                         qualified_name="pulp::signal::SpectralGateT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::SpectralGateT<float>",
                       "operation": "member_call", "member": "set_threshold_magnitude",
                       "arguments": "0.0f"}],
    ),
    capability(
        key="signal.spectral-frame-blur", domain="signal",
        summary="Prepared causal finite moving-average blur of complex spectral-frame magnitudes.",
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control; allocates bounded history",
                   "process": "audio frame owner", "reset": "audio frame owner",
                   "release": "destruction off audio"},
        state_model="Prepared bounded magnitude history, running means, counts, and retained phases.",
        seed_model="none",
        determinism={"repeatability": "tolerance_bounded", "block_partition": "not_applicable",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="prepared coherent channel groups of one-sided complex spectra",
        output_domain="in-place temporally blurred complex spectra",
        units=["bins", "channels", "frames", "linear magnitude", "bytes"],
        latency="zero additional frame-domain latency",
        tail="at most blur_frames retained analysis frames",
        scheduling="one supplied spectral frame per process call",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/spectral_gate_blur.hpp",
                         qualified_name="pulp::signal::SpectralFrameBlurT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::SpectralFrameBlurT<float>",
                       "operation": "member_call", "member": "prepare", "arguments": "1, 1, 1"}],
    ),
    capability(
        key="signal.dynamic-eq", domain="signal",
        summary="Fixed-state threshold-driven single-band dynamic equalization.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control coefficient design",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed band-pass biquad, peak envelope, parameters, and gain telemetry.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite mono audio plus frequency, Q, threshold, range, and timing controls",
        output_domain="dynamically equalized mono audio plus detector and gain telemetry",
        units=["samples", "hertz", "Q", "decibels", "milliseconds", "normalized activity"],
        latency="zero", tail="recursive biquad and envelope decay until reset",
        scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/dynamic_eq.hpp",
                         qualified_name="pulp::signal::DynamicEqBandT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::DynamicEqBandT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.spectral-morph", domain="signal",
        summary="Allocation-free magnitude and phase morphing between coherent complex spectra.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control; allocation-free geometry setup",
                   "process": "audio frame owner", "reset": "audio frame owner", "release": "none"},
        state_model="Fixed interpolation policy and prepared channel/bin geometry; spectral frames are caller-owned.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="two prepared coherent channel groups of one-sided complex spectra and normalized morph amounts",
        output_domain="caller-owned magnitude- and phase-morphed complex spectra",
        units=["bins", "channels", "linear magnitude", "radians", "normalized amount"],
        latency="zero additional frame-domain latency", tail="none",
        scheduling="one supplied paired spectral frame or disjoint bin partitions",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/spectral_morph.hpp",
                         qualified_name="pulp::signal::SpectralMorphT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::SpectralMorphT<float>",
                       "operation": "member_call", "member": "prepare", "arguments": "1, 129"}],
    ),
    capability(
        key="signal.cross-feedback-multitap-delay", domain="signal",
        summary="Prepared wet-only stereo multitap delay with bounded normalized cross-feedback.",
        rt_class="mixed",
        lifecycle={"construction": "control", "prepare": "control; allocates bounded stereo delay storage",
                   "process": "audio", "reset": "audio", "release": "destruction off audio"},
        state_model="Prepared stereo delay histories, up to eight tap definitions, derived pan weights, and a bounded feedback matrix.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite stereo audio plus bounded tap, feedback, cross-feedback, pan, and width controls",
        output_domain="wet-only delayed stereo audio",
        units=["samples", "milliseconds", "linear gain", "normalized amount", "tap index"],
        latency="zero direct-path algorithmic latency",
        tail="latest tap delay without feedback; unbounded decay while a nonzero feedback route is active",
        scheduling="sample-continuous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/cross_feedback_multitap_delay.hpp",
                         qualified_name="pulp::signal::CrossFeedbackMultitapDelayT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint",
                       "binding": "pulp::signal::CrossFeedbackMultitapDelayT<float>",
                       "operation": "member_call", "member": "prepare",
                       "arguments": "48000.0, 100.0"}],
    ),
    capability(
        key="signal.de-esser", domain="signal",
        summary="Prepared split-band de-essing with an independent frequency-selective detector.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control coefficient design",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed detector biquad, peak envelope, Linkwitz-Riley split, configuration, modes, and gain telemetry.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite mono audio plus detector, split, threshold, range, timing, bypass, and listen controls",
        output_domain="de-essed mono or detector-listen audio plus detector and gain-reduction telemetry",
        units=["samples", "hertz", "Q", "decibels", "milliseconds"],
        latency="zero", tail="recursive detector, envelope, and crossover decay until reset",
        scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/de_esser.hpp",
                         qualified_name="pulp::signal::DeEsserT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::DeEsserT<float>",
                       "operation": "member_call", "member": "prepare", "arguments": "48000.0f"}],
    ),
    capability(
        key="signal.expander", domain="signal",
        summary="Prepared bounded stereo upward or downward expansion with shared dynamics telemetry.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control detector setup",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Fixed two-channel envelope state, bounded curve configuration, bypass state, and signed gain telemetry.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite stereo audio plus expansion mode, threshold, ratio, range, knee, timing, detector, and link controls",
        output_domain="expanded stereo audio plus signed gain and gain-reduction telemetry",
        units=["samples", "decibels", "ratio", "milliseconds", "normalized link"],
        latency="zero", tail="none", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/expander.hpp",
                         qualified_name="pulp::signal::ExpanderT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::ExpanderT<float>",
                       "operation": "member_call", "member": "prepare", "arguments": "48000.0f"}],
    ),
    capability(
        key="signal.explicit-q-resonator-bank", domain="signal",
        summary=(
            "Prepared fixed-capacity band-pass resonator bank with explicit frequency, Q, "
            "gain, envelope, and transactional transition controls."
        ),
        rt_class="mixed",
        lifecycle={"construction": "control",
                   "prepare": "control; allocates bounded retained state and stages recipes",
                   "process": "audio; control publishes through latest-value SPSC handoff",
                   "reset": "audio", "release": "destruction off audio"},
        state_model=(
            "Prepared fixed-capacity double-precision SVF and envelope state plus a "
            "three-slot recipe handoff and exact-duration transition state."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite mono audio and explicit per-band frequency, Q, gain, and ballistics",
        output_domain="summed resonator audio plus per-band pre-gain output and envelope",
        units=["samples", "frames", "hertz", "Q", "decibels", "milliseconds"],
        latency="zero",
        tail="recursive IIR decay bounded by the configured frequency and Q",
        scheduling="sample-synchronous with recipe adoption at sample boundaries",
        bindings=[binding(
            role="entrypoint", kind="cpp_type",
            include="pulp/signal/explicit_q_resonator_bank.hpp",
            qualified_name="pulp::signal::ExplicitQResonatorBankT<float>",
            target="Pulp::signal",
        )],
        _link_probes=[{
            "role": "entrypoint", "binding": "pulp::signal::ExplicitQResonatorBankT<float>",
            "operation": "member_call", "member": "reset", "arguments": "",
        }],
    ),
    capability(
        key="signal.spectral-delay-matrix", domain="signal",
        summary=(
            "Prepared per-bin spectral delay and attenuation with bounded history and "
            "race-free frame-boundary table publication."
        ),
        rt_class="mixed",
        lifecycle={"construction": "control",
                   "prepare": "control; allocates bounded frame history and compiles tables",
                   "process": "audio; control publishes through latest-value SPSC handoff",
                   "reset": "audio; reset or history-only purge",
                   "release": "destruction off audio"},
        state_model=(
            "Prepared spectral frame engine, coherent per-channel complex-bin history, and "
            "three-slot delay/attenuation table handoff."
        ),
        seed_model="none",
        determinism={"repeatability": "tolerance_bounded", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="finite planar audio and normalized-frequency delay/attenuation breakpoints",
        output_domain="coherent planar audio with frame-quantized per-bin content delay",
        units=["samples", "frames", "bins", "milliseconds", "decibels", "linear gain"],
        latency="fixed spectral-frame engine latency; content delay is D times analysis hop",
        tail="finite engine latency plus the prepared maximum content-delay history",
        scheduling="streaming overlap-add with table adoption only at frame boundaries",
        bindings=[binding(
            role="entrypoint", kind="cpp_type", include="pulp/signal/spectral_delay_matrix.hpp",
            qualified_name="pulp::signal::SpectralDelayMatrixT<float>", target="Pulp::signal",
        )],
        _link_probes=[{
            "role": "entrypoint", "binding": "pulp::signal::SpectralDelayMatrixT<float>",
            "operation": "member_call", "member": "reset", "arguments": "",
        }],
    ),
    capability(
        key="signal.early-reflections", domain="signal",
        summary=(
            "Bounded feed-forward early-reflection tap bank producing a stereo reflection pattern "
            "from validated per-tap delay, gain, and pan."
        ),
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control delay-line allocation",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model=(
            "Fixed-capacity delay history plus the committed tap list; feed-forward only, so no "
            "recursive state accumulates."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio plus a bounded tap list of delay, gain, and pan",
        output_domain="stereo early-reflection pattern",
        units=["samples", "milliseconds", "linear gain"],
        latency="per-tap delay", tail="longest configured tap",
        scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/early_reflections.hpp",
                         qualified_name="pulp::signal::EarlyReflectionsT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::EarlyReflectionsT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.auto-ducked-send", domain="signal",
        summary=(
            "Envelope-following send that ducks a wet path against a dry key signal with bounded "
            "attack, release, threshold, and range."
        ),
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control envelope setup",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Single envelope follower plus the committed duck configuration.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="wet and dry audio plus bounded threshold, range, attack, and release",
        output_domain="ducked stereo send",
        units=["samples", "decibels", "milliseconds"],
        latency="zero", tail="envelope release", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/auto_ducked_send.hpp",
                         qualified_name="pulp::signal::AutoDuckedSendT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::AutoDuckedSendT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.comb-filter", domain="signal",
        summary=(
            "Prepared feedforward, feedback, and Schroeder allpass comb filters with exact integer "
            "delays, transactional configuration, and typed fault recovery."
        ),
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control delay-line allocation",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model=(
            "Fixed-capacity fractional delay history plus the committed mode/delay/gain "
            "configuration; recursive modes snap their stored state to zero."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio plus a bounded mode, integer delay, and stable feedback gain",
        output_domain="comb-filtered audio with typed status",
        units=["samples", "linear gain"],
        latency="zero", tail="recursive decay in feedback and allpass modes",
        scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/comb_filter.hpp",
                         qualified_name="pulp::signal::CombFilterT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::CombFilterT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.filter-morph", domain="signal",
        summary=(
            "Continuous morph across lowpass, bandpass, highpass, and notch responses with a stable "
            "coefficient path and no discontinuity at type boundaries."
        ),
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control coefficient design",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model="Biquad state plus the current morph position, cutoff, and resonance.",
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio plus a bounded morph position, cutoff, and resonance",
        output_domain="filtered audio",
        units=["samples", "hertz", "normalized morph position", "Q"],
        latency="zero", tail="recursive IIR decay", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/filter_morph.hpp",
                         qualified_name="pulp::signal::FilterMorphT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::FilterMorphT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.formant-filter-bank", domain="signal",
        summary=(
            "Bounded parallel formant resonator bank with vowel presets and transactional "
            "reconfiguration for vocal-character shaping."
        ),
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control resonator allocation",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model=(
            "Up to MaxFormants parallel resonator states plus the committed formant recipe; "
            "configuration is rejected atomically rather than partially applied."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio plus bounded formant center, bandwidth, and gain specifications",
        output_domain="formant-shaped audio with typed configure status",
        units=["samples", "hertz", "decibels"],
        latency="zero", tail="recursive resonator decay", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/formant_filter_bank.hpp",
                         qualified_name="pulp::signal::FormantFilterBankT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::FormantFilterBankT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.graphic-eq", domain="signal",
        summary=(
            "Bounded multi-band graphic equalizer container with transactional band commits and an "
            "optional sample-counted crossfade between configurations."
        ),
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control band allocation",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model=(
            "Up to MaxBands biquad sections plus an optional transition bank; a rejected "
            "configuration leaves the committed bank untouched."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio plus bounded per-band frequency, gain, and Q controls",
        output_domain="equalized audio with typed prepare and configure status",
        units=["samples", "hertz", "decibels", "Q"],
        latency="zero", tail="recursive IIR decay", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/graphic_eq.hpp",
                         qualified_name="pulp::signal::GraphicEqT<float, 31>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::GraphicEqT<float, 31>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.tilt-eq", domain="signal",
        summary=(
            "Multi-channel tilt equalizer trading low- against high-shelf gain around a pivot "
            "frequency from a single control."
        ),
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control coefficient design",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model=(
            "Per-channel shelf cascade state plus the committed pivot and tilt; set_config "
            "reinstalls coefficients and clears history rather than crossfading."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio plus a bounded pivot frequency and signed tilt amount",
        output_domain="tilt-equalized audio",
        units=["samples", "hertz", "decibels"],
        latency="zero", tail="recursive IIR decay", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/tilt_eq.hpp",
                         qualified_name="pulp::signal::TiltEqT<float, 2>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::TiltEqT<float, 2>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.transfer-curve", domain="signal",
        summary=(
            "Bounded monotonic transfer-curve shaper prepared from validated breakpoints, with "
            "typed rejection of non-monotonic or out-of-range input."
        ),
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control curve preparation",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model=(
            "A prepared immutable curve table plus the committed breakpoint set; preparation is "
            "transactional so a rejected curve leaves the previous one in place."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio plus a bounded monotonic breakpoint list",
        output_domain="shaped audio with typed prepare status",
        units=["samples", "linear amplitude"],
        latency="zero", tail="none", scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/transfer_curve.hpp",
                         qualified_name="pulp::signal::TransferCurveT<float, 32>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::TransferCurveT<float, 32>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.parallel-dynamics", domain="signal",
        summary=(
            "Bounded parallel dynamics mixer blending a dry path against processed bands with "
            "latency-aligned summing and transactional configuration."
        ),
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control buffer allocation",
                   "process": "audio", "reset": "audio", "release": "none"},
        state_model=(
            "Fixed-capacity per-band mix buffers plus the committed blend configuration; a "
            "rejected configuration leaves the previous blend in place."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="audio plus bounded per-band blend and alignment controls",
        output_domain="summed parallel-processed audio",
        units=["samples", "linear gain"],
        latency="aligned across parallel paths", tail="none",
        scheduling="block-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/parallel_dynamics.hpp",
                         qualified_name="pulp::signal::ParallelDynamicsMixerT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint",
                       "binding": "pulp::signal::ParallelDynamicsMixerT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.diffusion-network", domain="signal",
        summary=(
            "Prepared stereo Schroeder allpass cascade with energy-preserving inter-channel "
            "rotation, for transient smearing without a feedback tank or reverb policy."
        ),
        rt_class="audio",
        lifecycle={"construction": "control",
                   "prepare": "control; allocates the per-stage stereo delay rings",
                   "process": "audio; configure() is control-thread but allocation-free",
                   "reset": "audio", "release": "none"},
        state_model=(
            "Fixed-capacity per-stage stereo rings sized by the prepared maximum delay, plus the "
            "committed stage delay/gain and stereo-width configuration and its derived integer "
            "delays. A rejected prepare or configure leaves the previous committed state in "
            "place, and reset logically empties the rings rather than resizing them."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain=(
            "stereo audio plus a bounded stage count, per-stage delay in milliseconds, stable "
            "allpass gains, and a normalized stereo width"
        ),
        output_domain="diffused stereo audio with reported latency and tail bounds",
        units=["samples", "milliseconds", "hertz", "linear gain", "normalized width"],
        latency="earliest observable response cached by bounded left/right impulse probes during "
                "prepare or configure; includes mixed-gain route cancellation and recursive "
                "rerouting",
        tail="mathematically infinite for any non-zero allpass gain, reported as -1; a zero-gain "
             "cascade is feed-forward and reports a finite sample bound",
        scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/diffusion_network.hpp",
                         qualified_name="pulp::signal::DiffusionNetworkT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::DiffusionNetworkT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.spectral-cross-synthesis", domain="signal",
        summary=(
            "Prepared source-filter cross-synthesis that transfers a modulator cepstral envelope "
            "onto carrier phase and residual in the log-magnitude domain."
        ),
        rt_class="audio",
        lifecycle={"construction": "control",
                   "prepare": "control; allocates the analyzer, envelope history, and frame scratch",
                   "process": "audio frame owner", "reset": "audio frame owner", "release": "none"},
        state_model=(
            "Prepared channel/bin geometry and cepstral analyzer scratch plus per-channel smoothed "
            "carrier and modulator log-envelope history with validity flags; spectral frames are "
            "caller-owned. Rejected prepare and set_config calls are transactional and leave the "
            "committed configuration and history in place, and reset clears only the temporal "
            "envelope history."
        ),
        seed_model="none",
        determinism={"repeatability": "bit_exact", "block_partition": "not_applicable",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain=(
            "two coherent one-sided complex channel groups, carrier and modulator, plus a bounded "
            "envelope transfer amount, dry/wet mix, smoothing time in frames, symmetric transfer "
            "bound, and analysis magnitude floor"
        ),
        output_domain=(
            "caller-owned complex spectra carrying the carrier phase and residual under the "
            "transferred modulator envelope, optionally RMS-matched to the carrier"
        ),
        units=["bins", "channels", "linear magnitude", "decibels", "frames", "normalized amount"],
        latency="zero additional frame-domain latency", tail="none",
        scheduling="one supplied coherent carrier and modulator frame pair per prepared channel group",
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/spectral_cross_synthesis.hpp",
                         qualified_name="pulp::signal::SpectralCrossSynthesisT<float>",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint",
                       "binding": "pulp::signal::SpectralCrossSynthesisT<float>",
                       "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
    capability(
        key="signal.tempo-delay-wrapper", domain="signal", status="experimental", rt_class="mixed",
        summary="Prepared stereo tempo delay with owned history, bounded feedback, and fixed-head retiming.",
        lifecycle={"construction": "control", "prepare": "control; allocates bounded stereo history",
                   "process": "audio", "reset": "audio", "release": "control"},
        state_model="Prepared left/right fractional histories, bounded feedback/crossfeed, and transactional tempo targets.",
        seed_model="none",
        input_domain="finite stereo audio plus bounded sample or BeatDivision delay targets",
        output_domain="wet-only stereo audio with sample-synchronous delayed output",
        units=["samples", "beats per minute", "linear amplitude", "normalized amount"],
        latency="zero direct-path algorithmic latency",
        tail="configured delay when feedback is zero; unbounded while feedback is active",
        scheduling="sample-synchronous fixed-head crossfade; invariant under callback partitioning",
        determinism={"repeatability": "tolerance_bounded", "block_partition": "invariant",
                     "platform_scope": "same_build", "transport_history": "irrelevant"},
        bindings=[binding(role="entrypoint", kind="cpp_type",
                         include="pulp/signal/tempo_delay_wrapper.hpp",
                         qualified_name="pulp::signal::TempoDelayWrapper",
                         target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::TempoDelayWrapper",
                       "operation": "member_call", "member": "prepare",
                       "arguments": "48000.0, 256"}],
    ),
    capability(
        key="signal.lookup-table", domain="signal",
        summary="Prepared lookup-table interpolation for bounded scalar shaping.",
        rt_class="audio",
        lifecycle={"construction": "control", "prepare": "control", "process": "audio", "reset": "none", "release": "control"},
        state_model="Immutable prepared table and input range.",
        seed_model="none",
        determinism={"repeatability": "tolerance_bounded", "block_partition": "invariant", "platform_scope": "same_build", "transport_history": "irrelevant"},
        input_domain="scalar audio",
        output_domain="scalar audio",
        units=["normalized scalar"],
        latency="zero",
        tail="none",
        scheduling="sample-synchronous",
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/lookup_table.hpp", qualified_name="pulp::signal::LookupTableT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::LookupTableT<float>", "operation": "member_call", "member": "process", "arguments": "0.0f"}],
    ),
    capability(
        key="signal.parametric-eq", domain="signal", status="experimental", rt_class="mixed",
        summary="Bounded arbitrary-band parametric equalizer with transactional configuration and response analysis.",
        lifecycle={"construction": "control", "prepare": "control", "process": "audio", "reset": "audio", "release": "control"},
        state_model="Fixed-capacity double-buffered SOS cascades with bounded transition state; rejected configurations preserve the active cascade.",
        seed_model="none", input_domain="scalar audio and bounded ordered EQ bands", output_domain="sample-synchronous filtered audio",
        units=["hertz", "decibels", "Q", "samples", "linear amplitude"], latency="zero additional algorithmic latency",
        tail="bounded by the configured SOS state", scheduling="sample-synchronous",
        determinism={"repeatability": "tolerance_bounded", "block_partition": "invariant", "platform_scope": "same_build", "transport_history": "irrelevant"},
        bindings=[binding(role="entrypoint", kind="cpp_type", include="pulp/signal/parametric_eq.hpp",
                          qualified_name="pulp::signal::ParametricEqT<float>", target="Pulp::signal")],
        _link_probes=[{"role": "entrypoint", "binding": "pulp::signal::ParametricEqT<float>", "operation": "member_call", "member": "reset", "arguments": ""}],
    ),
]
