// control_standalone_registry.inc -- the plug-in factory registry of the
// canonical Standalone control host: the sequencer channel, timeline session,
// signal-graph authority, sample-region target, author hooks, runtime
// evaluator and vendor operations a plug-in installs for its Standalone.
//
// Included inside namespace pulp::inspect by exactly one linked composition
// (control_standalone_host.cpp or control_standalone_host_contract.cpp), so
// each definition has one home in any build. A composition that defines
// PULP_CONTROL_STANDALONE_REGISTRY_REFUSES_RUNTIME_EVALUATOR before the
// include refuses the runtime evaluator factory.

namespace {

std::atomic<detail::StandaloneSequencerStateChannelFactory>& sequencer_channel_factory() {
    static std::atomic<detail::StandaloneSequencerStateChannelFactory> factory{nullptr};
    return factory;
}

#ifndef PULP_CONTROL_STANDALONE_REGISTRY_REFUSES_RUNTIME_EVALUATOR
std::atomic<detail::StandaloneRuntimeEvaluatorFactory>& evaluator_factory() {
    static std::atomic<detail::StandaloneRuntimeEvaluatorFactory> factory{nullptr};
    return factory;
}
#endif

std::atomic<detail::StandaloneControlAuthorHooksFactory>& author_hooks_factory() {
    static std::atomic<detail::StandaloneControlAuthorHooksFactory> factory{nullptr};
    return factory;
}

std::atomic<detail::StandaloneTimelineDocumentSessionFactory>& timeline_document_session_factory() {
    static std::atomic<detail::StandaloneTimelineDocumentSessionFactory> factory{nullptr};
    return factory;
}

std::atomic<detail::StandaloneSignalGraphAuthorityFactory>& signal_graph_authority_factory() {
    static std::atomic<detail::StandaloneSignalGraphAuthorityFactory> factory{nullptr};
    return factory;
}

std::atomic<detail::StandaloneSampleRegionTargetFactory>& sample_region_target_factory() {
    static std::atomic<detail::StandaloneSampleRegionTargetFactory> factory{nullptr};
    return factory;
}

std::atomic<StandaloneVendorOperationsFactory>& vendor_operations_factory() {
    static std::atomic<StandaloneVendorOperationsFactory> factory{nullptr};
    return factory;
}

} // namespace

namespace detail {

bool install_standalone_control_author_hooks_factory(
    StandaloneControlAuthorHooksFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneControlAuthorHooksFactory>(nullptr);
    return author_hooks_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

StandaloneControlAuthorHooks create_standalone_control_author_hooks(format::Processor& processor) {
    const auto factory = author_hooks_factory().load(std::memory_order_acquire);
    return factory ? factory(processor) : StandaloneControlAuthorHooks{};
}

bool install_standalone_sequencer_state_channel_factory(
    StandaloneSequencerStateChannelFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneSequencerStateChannelFactory>(nullptr);
    return sequencer_channel_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

std::shared_ptr<state::SequencerStateChannel>
create_standalone_sequencer_state_channel(format::Processor& processor) {
    const auto factory = sequencer_channel_factory().load(std::memory_order_acquire);
    return factory ? factory(processor) : nullptr;
}

#ifdef PULP_CONTROL_STANDALONE_REGISTRY_REFUSES_RUNTIME_EVALUATOR
// A composition without runtime evaluation refuses the factory, so a plug-in
// that installs one learns it will never run rather than holding it unused.
bool install_standalone_runtime_evaluator_factory(StandaloneRuntimeEvaluatorFactory) noexcept {
    return false;
}

std::shared_ptr<RuntimeEvaluator> create_standalone_runtime_evaluator(format::Processor&,
                                                                      format::ViewBridge&) {
    return {};
}
#else
bool install_standalone_runtime_evaluator_factory(
    StandaloneRuntimeEvaluatorFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneRuntimeEvaluatorFactory>(nullptr);
    return evaluator_factory().compare_exchange_strong(expected, factory, std::memory_order_release,
                                                       std::memory_order_relaxed);
}

std::shared_ptr<RuntimeEvaluator> create_standalone_runtime_evaluator(format::Processor& processor,
                                                                      format::ViewBridge& bridge) {
    const auto factory = evaluator_factory().load(std::memory_order_acquire);
    return factory ? factory(processor, bridge) : nullptr;
}
#endif

bool install_standalone_timeline_document_session_factory(
    StandaloneTimelineDocumentSessionFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneTimelineDocumentSessionFactory>(nullptr);
    return timeline_document_session_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

std::optional<ControlTimelineDocumentSessionSource>
create_standalone_timeline_document_session_source(const ControlAdmissionPlan& plan) {
    const auto factory = timeline_document_session_factory().load(std::memory_order_acquire);
    return factory ? factory(plan) : std::nullopt;
}

bool install_standalone_signal_graph_authority_factory(
    StandaloneSignalGraphAuthorityFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneSignalGraphAuthorityFactory>(nullptr);
    return signal_graph_authority_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

pulp::host::SignalGraphControlAuthority*
create_standalone_signal_graph_authority(format::Processor& processor) {
    const auto factory = signal_graph_authority_factory().load(std::memory_order_acquire);
    return factory ? factory(processor) : nullptr;
}

bool install_standalone_sample_region_target_factory(
    StandaloneSampleRegionTargetFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneSampleRegionTargetFactory>(nullptr);
    return sample_region_target_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

std::shared_ptr<ControlSampleRegionTarget>
create_standalone_sample_region_target(format::Processor& processor, state::StateStore& store,
                                       ControlSampleRegionGeneration& generation) {
    const auto factory = sample_region_target_factory().load(std::memory_order_acquire);
    return factory ? factory(processor, store, generation) : nullptr;
}

} // namespace detail

bool install_standalone_vendor_operations_factory(
    StandaloneVendorOperationsFactory factory) noexcept {
    if (!factory)
        return false;
    auto expected = static_cast<StandaloneVendorOperationsFactory>(nullptr);
    return vendor_operations_factory().compare_exchange_strong(
        expected, factory, std::memory_order_release, std::memory_order_relaxed);
}

std::shared_ptr<const ControlVendorOperationHandlers>
create_standalone_vendor_operations(format::Processor& processor, state::StateStore& store) {
    const auto factory = vendor_operations_factory().load(std::memory_order_acquire);
    return factory ? factory(processor, store) : nullptr;
}
