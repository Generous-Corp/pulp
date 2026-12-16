#include "timeline_graph_binding_internal.hpp"

#include <pulp/timeline/track_audibility.hpp>

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pulp::host::detail::timeline_graph_binding {

namespace {

std::unordered_set<NodeId> nodes_reaching_audio_sinks(const SignalGraph::PreparedTopologyEdit& edit,
                                                      NodeId destination, NodeId mixer = 0) {
    // MIDI can drive an instrument whose audio reaches a sink. Follow every
    // directed dependency, cutting only this track's mixer, not shared buses.
    std::unordered_multimap<NodeId, NodeId> predecessors;
    for (const auto& edge : edit.connections())
        predecessors.emplace(edge.dest_node, edge.source_node);
    std::vector<NodeId> pending{destination};
    for (const auto& node : edit.nodes()) {
        if (node.type == NodeType::AudioOutput)
            pending.push_back(node.id);
    }
    std::unordered_set<NodeId> reachable;
    while (!pending.empty()) {
        const auto node = pending.back();
        pending.pop_back();
        if (node == mixer || !reachable.insert(node).second)
            continue;
        const auto [first, last] = predecessors.equal_range(node);
        for (auto edge = first; edge != last; ++edge)
            pending.push_back(edge->second);
    }
    return reachable;
}

bool is_event_only(std::span<const timeline::DevicePlacement> chain) noexcept {
    return !chain.empty() && std::ranges::all_of(chain, [](const auto& placement) {
        return placement.configuration.slot_kind == timeline::DeviceSlotKind::EventToEvent;
    });
}

bool is_event_only_route(const SignalGraph::PreparedTopologyEdit& edit,
                         const TimelineTrackGraphRoute& route,
                         std::span<const timeline::DevicePlacement> chain) {
    if (!is_event_only(chain) || route.device_routes.size() != chain.size())
        return false;
    const auto reachable = nodes_reaching_audio_sinks(edit, route.audio_destination);
    if (route.midi_destination != 0 && reachable.contains(route.midi_destination))
        return false;
    return std::ranges::all_of(route.device_routes, [&](const auto& device) {
        return edit.node(device.plugin_node) && !reachable.contains(device.plugin_node);
    });
}

} // namespace

TimelineGraphAdmission validate_timeline_graph_routes(
    const SignalGraph& graph, const SignalGraph::PreparedTopologyEdit& edit,
    const playback::PlaybackProgram& program, std::span<const TimelineTrackGraphRoute> ordered,
    const TimelineGraphBindingConfig& config, std::vector<NodeId>& claimed_device_nodes,
    std::vector<std::vector<TimelineAutomationRouteMetadata>>& route_metadata) {
    const auto& project = program.project_owner();
    const auto* sequence = project ? project->find_sequence(program.sequence_id()) : nullptr;
    for (std::size_t index = 0; index < ordered.size(); ++index) {
        const auto& route = ordered[index];
        if (!route.track_id.valid())
            return reject(TimelineGraphAdmissionCode::MissingTrack, 0, 0, route.track_id);
        if (index != 0 && route.track_id == ordered[index - 1].track_id)
            return reject(TimelineGraphAdmissionCode::DuplicateTrack, 2, 1, route.track_id);
        const auto* program_track = program.find_track(route.track_id);
        if (program_track == nullptr)
            return reject(TimelineGraphAdmissionCode::MissingTrack, 0, 1, route.track_id);
        const auto* destination = edit.node(route.audio_destination);
        if (destination == nullptr)
            return reject(TimelineGraphAdmissionCode::MissingDestination, 0, 1, route.track_id,
                          route.audio_destination);
        const auto first = static_cast<std::uint64_t>(route.audio_destination_first_port);
        const auto last = first + config.audio_channels;
        if (last > static_cast<std::uint64_t>(std::max(0, destination->num_input_ports)))
            return reject(TimelineGraphAdmissionCode::DestinationPortRange, last,
                          std::max(0, destination->num_input_ports), route.track_id,
                          route.audio_destination);
        if (route.midi_destination != 0 && edit.node(route.midi_destination) == nullptr)
            return reject(TimelineGraphAdmissionCode::MissingDestination, 0, 1, route.track_id,
                          route.midi_destination);
        const bool has_post_source = route.post_device_audio_source != 0;
        const bool has_post_destination = route.post_mixer_audio_destination != 0;
        if (has_post_source != has_post_destination)
            return reject(TimelineGraphAdmissionCode::IncompletePostDeviceRoute, 1, 2,
                          route.track_id);
        const auto* authored = sequence ? sequence->find_track(route.track_id) : nullptr;
        const auto chain =
            authored ? authored->device_chain() : std::span<const timeline::DevicePlacement>{};
        const bool resolver_owned_candidate =
            !chain.empty() && !has_post_source && route.device_routes.empty() &&
            route.midi_destination == 0 && std::ranges::all_of(chain, [](const auto& placement) {
                return placement.configuration.device_kind == timeline::DeviceKind::BuiltIn;
            });
        if (has_post_source) {
            const auto* source = edit.node(route.post_device_audio_source);
            const auto* post_destination = edit.node(route.post_mixer_audio_destination);
            if (!source)
                return reject(TimelineGraphAdmissionCode::MissingDestination, 0, 1, route.track_id,
                              route.post_device_audio_source);
            if (!post_destination)
                return reject(TimelineGraphAdmissionCode::MissingDestination, 0, 1, route.track_id,
                              route.post_mixer_audio_destination);
            const auto source_last =
                static_cast<std::uint64_t>(route.post_device_audio_source_first_port) +
                config.audio_channels;
            if (source_last > static_cast<std::uint64_t>(std::max(0, source->num_output_ports)))
                return reject(TimelineGraphAdmissionCode::SourcePortRange, source_last,
                              std::max(0, source->num_output_ports), route.track_id,
                              route.post_device_audio_source);
            const auto destination_last =
                static_cast<std::uint64_t>(route.post_mixer_audio_destination_first_port) +
                config.audio_channels;
            if (destination_last >
                static_cast<std::uint64_t>(std::max(0, post_destination->num_input_ports)))
                return reject(TimelineGraphAdmissionCode::DestinationPortRange, destination_last,
                              std::max(0, post_destination->num_input_ports), route.track_id,
                              route.post_mixer_audio_destination);
        }
        if (!resolver_owned_candidate) {
            const auto automation_admission = detail::validate_timeline_automation_routes(
                graph, *program_track, route.device_routes, claimed_device_nodes,
                route_metadata[index]);
            if (!automation_admission)
                return automation_admission;
        }
    }

    return {};
}

bool prepared_mixer_covers_devices(const TimelineGraphBindingState& state, timeline::ItemId id,
                                   const timeline::Track* authored) noexcept {
    if (std::ranges::binary_search(state.post_device_routed_track_ids, id))
        return true;
    if (!authored || !std::ranges::binary_search(state.event_only_routed_track_ids, id) ||
        !is_event_only(authored->device_chain()))
        return false;
    const auto* prepared = state.program->find_track(id);
    return prepared &&
           std::ranges::equal(authored->device_chain(), prepared->ordered_device_placement_ids(),
                              {}, &timeline::DevicePlacement::id);
}

TimelineGraphAdmission
validate_post_device_audio_paths(const SignalGraph::PreparedTopologyEdit& edit,
                                 const playback::PlaybackProgram& program,
                                 std::span<const TimelineTrackGraphRoute> routes,
                                 std::span<const std::shared_ptr<TimelineGraphBoundTrack>> tracks,
                                 std::vector<timeline::ItemId>& event_only_routed_track_ids) {
    const auto& project = program.project_owner();
    const auto* sequence = project ? project->find_sequence(program.sequence_id()) : nullptr;
    for (std::size_t index = 0; index < routes.size(); ++index) {
        const auto& route = routes[index];
        if (route.post_device_audio_source == 0) {
            // Certify the completed candidate, after every track's connections
            // are installed. Another route can connect a downstream instrument.
            const auto* authored = sequence ? sequence->find_track(route.track_id) : nullptr;
            const auto chain =
                authored ? authored->device_chain() : std::span<const timeline::DevicePlacement>{};
            const bool event_only_route = is_event_only_route(edit, route, chain);
            const auto* track = program.find_track(route.track_id);
            if (!track->ordered_device_placement_ids().empty() && !track->mixer().transparent() &&
                !event_only_route)
                return reject(TimelineGraphAdmissionCode::MissingPostDeviceRoute, 0, 1,
                              route.track_id);
            if (event_only_route)
                event_only_routed_track_ids.push_back(route.track_id);
            continue;
        }
        const auto reachable = nodes_reaching_audio_sinks(edit, route.post_mixer_audio_destination,
                                                          tracks[index]->mixer_node);
        if (reachable.contains(route.post_device_audio_source))
            return reject(TimelineGraphAdmissionCode::PostDeviceAudioBypass, 0, 0, route.track_id,
                          route.post_device_audio_source);
        if (route.midi_destination != 0 && reachable.contains(route.midi_destination))
            return reject(TimelineGraphAdmissionCode::PostDeviceAudioBypass, 0, 0, route.track_id,
                          route.midi_destination);
        for (const auto& device : route.device_routes) {
            if (reachable.contains(device.plugin_node))
                return reject(TimelineGraphAdmissionCode::PostDeviceAudioBypass, 0, 0,
                              route.track_id, device.plugin_node);
        }
        // Prove the route even with no current clips: adoption can add audio
        // without preparing another topology.
        if (reachable.contains(tracks[index]->audio_node))
            return reject(TimelineGraphAdmissionCode::PostDeviceAudioBypass, 0, 0, route.track_id,
                          tracks[index]->audio_node);
    }
    return {};
}

TimelineGraphAdmission
reconcile_track_connections(const std::unique_ptr<SignalGraph::PreparedTopologyEdit>& edit,
                            const std::shared_ptr<TimelineGraphBoundTrack>& track,
                            const TimelineTrackGraphRoute& route,
                            const TimelineGraphBindingConfig& config) {
    const bool explicit_post = route.post_device_audio_source != 0;
    const auto mixer_destination =
        explicit_post ? route.post_mixer_audio_destination : route.audio_destination;
    const auto mixer_destination_first_port = explicit_post
                                                  ? route.post_mixer_audio_destination_first_port
                                                  : route.audio_destination_first_port;
    // A final-bus destination has no pre-device audio path. Sum arrangement
    // audio with the device output before the one track mixer instead.
    const bool arrangement_at_mixer =
        !explicit_post || (route.audio_destination == mixer_destination &&
                           route.audio_destination_first_port == mixer_destination_first_port);
    const auto pre_dest_node = arrangement_at_mixer ? track->mixer_node : route.audio_destination;
    const auto pre_dest_first_port = arrangement_at_mixer ? 0 : route.audio_destination_first_port;
    for (const auto& connection : std::vector<Connection>(edit->connections())) {
        bool desired = false;
        if (connection.source_node == track->audio_node && !connection.midi &&
            !connection.feedback && !connection.automation && !connection.audio_rate_modulation &&
            !connection.sidechain && connection.source_port < config.audio_channels) {
            desired = connection.dest_node == pre_dest_node &&
                      connection.dest_port ==
                          static_cast<PortIndex>(pre_dest_first_port + connection.source_port);
        } else if (connection.dest_node == track->mixer_node && !connection.midi &&
                   !connection.feedback && !connection.automation &&
                   !connection.audio_rate_modulation && !connection.sidechain &&
                   connection.dest_port < config.audio_channels) {
            desired = explicit_post && connection.source_node == route.post_device_audio_source &&
                      connection.source_port ==
                          static_cast<PortIndex>(route.post_device_audio_source_first_port +
                                                 connection.dest_port);
        } else if (connection.source_node == track->mixer_node && !connection.midi &&
                   !connection.feedback && !connection.automation &&
                   !connection.audio_rate_modulation && !connection.sidechain &&
                   connection.source_port < config.audio_channels) {
            desired = connection.dest_node == mixer_destination &&
                      connection.dest_port == static_cast<PortIndex>(mixer_destination_first_port +
                                                                     connection.source_port);
        } else if (connection.source_node == track->midi_node && connection.midi) {
            desired = route.midi_destination != 0 && connection.dest_node == route.midi_destination;
        } else if (connection.source_node != track->audio_node &&
                   connection.dest_node != track->mixer_node &&
                   connection.source_node != track->mixer_node &&
                   connection.source_node != track->midi_node) {
            continue;
        }
        if (!desired && !edit->disconnect(connection.source_node, connection.source_port,
                                          connection.dest_node, connection.dest_port)) {
            return reject(TimelineGraphAdmissionCode::GraphMutationFailed, 0, 0, route.track_id,
                          connection.source_node);
        }
    }
    const auto has_audio_edge = [&](NodeId source, PortIndex source_port, NodeId dest,
                                    PortIndex dest_port) {
        const DetachedAudioEdge expected{source, source_port, dest, dest_port};
        return std::ranges::any_of(edit->connections(), [&](const Connection& edge) {
            return is_plain_audio_edge(edge, expected);
        });
    };
    for (std::uint32_t channel = 0; channel < config.audio_channels; ++channel) {
        const auto source_port = static_cast<PortIndex>(channel);
        const auto pre_dest_port = static_cast<PortIndex>(pre_dest_first_port + channel);
        if (!has_audio_edge(track->audio_node, source_port, pre_dest_node, pre_dest_port) &&
            !edit->connect(track->audio_node, source_port, pre_dest_node, pre_dest_port))
            return reject(TimelineGraphAdmissionCode::GraphMutationFailed, channel, 0,
                          route.track_id, track->audio_node);
        if (explicit_post) {
            const auto post_source_port =
                static_cast<PortIndex>(route.post_device_audio_source_first_port + channel);
            if (!has_audio_edge(route.post_device_audio_source, post_source_port, track->mixer_node,
                                source_port) &&
                !edit->connect(route.post_device_audio_source, post_source_port, track->mixer_node,
                               source_port))
                return reject(TimelineGraphAdmissionCode::GraphMutationFailed, channel, 0,
                              route.track_id, route.post_device_audio_source);
        }
        const auto final_dest_port = static_cast<PortIndex>(mixer_destination_first_port + channel);
        if (!has_audio_edge(track->mixer_node, source_port, mixer_destination, final_dest_port) &&
            !edit->connect(track->mixer_node, source_port, mixer_destination, final_dest_port))
            return reject(TimelineGraphAdmissionCode::GraphMutationFailed, channel, 0,
                          route.track_id, track->mixer_node);
    }
    const bool midi_exists = route.midi_destination != 0 &&
                             std::any_of(edit->connections().begin(), edit->connections().end(),
                                         [&](const Connection& connection) {
                                             return connection.source_node == track->midi_node &&
                                                    connection.midi &&
                                                    connection.dest_node == route.midi_destination;
                                         });
    if (route.midi_destination != 0 && !midi_exists &&
        !edit->connect_midi(track->midi_node, route.midi_destination))
        return reject(TimelineGraphAdmissionCode::GraphMutationFailed, 0, 0, route.track_id,
                      track->midi_node);
    return {};
}

} // namespace pulp::host::detail::timeline_graph_binding

namespace pulp::host {

TimelineGraphAdmission TimelineGraphPlaybackBinding::preflight_mixer_audibility_edit(
    const timeline::Sequence& proposed) const {
    using detail::timeline_graph_binding::prepared_mixer_covers_devices;
    using detail::timeline_graph_binding::reject;
    const auto current = state_.read();
    if (!current || current->program->sequence_id() != proposed.id())
        return reject(TimelineGraphAdmissionCode::InvalidConfiguration, 0, 0, proposed.id());
    const auto audible = timeline::resolve_audibility(proposed.tracks());
    for (std::size_t index = 0; index < audible.size(); ++index) {
        const auto& track = proposed.tracks()[index];
        const bool needs_route = !audible[index] || track.mixer().phase_inverted ||
                                 timeline::has_track_mute_automation(track);
        if (needs_route && !track.device_chain().empty() &&
            !prepared_mixer_covers_devices(*current, track.id(), &track))
            return reject(TimelineGraphAdmissionCode::MissingPostDeviceRoute, 0, 1, track.id());
    }
    return {};
}

} // namespace pulp::host
