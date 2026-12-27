#include "shared_io_compute_plan.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

namespace pulp::gpu_audio::detail {

namespace {
std::uint64_t monotonic_now_ns() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

bool same_provider_identity(const SharedIoProviderIdentity& lhs,
                            const SharedIoProviderIdentity& rhs) noexcept {
    return lhs.provider == rhs.provider && lhs.authenticated == rhs.authenticated &&
           lhs.provider_revision == rhs.provider_revision && lhs.adapter_name == rhs.adapter_name &&
           lhs.adapter_backend == rhs.adapter_backend &&
           lhs.adapter_vendor_id == rhs.adapter_vendor_id &&
           lhs.adapter_device_id == rhs.adapter_device_id &&
           lhs.native_runtime_authenticated == rhs.native_runtime_authenticated &&
           lhs.native_runtime_name == rhs.native_runtime_name &&
           lhs.native_runtime_backend == rhs.native_runtime_backend &&
           lhs.native_runtime_registry_id == rhs.native_runtime_registry_id &&
           lhs.native_runtime_device_id == rhs.native_runtime_device_id;
}

SharedIoCalibrationProvenance make_provenance(const SharedIoProviderIdentity& identity,
                                              std::string source_revision) {
    return {.source_revision = std::move(source_revision),
            .provider_revision = identity.provider_revision,
            .adapter_name = identity.adapter_name,
            .adapter_backend = identity.adapter_backend,
            .adapter_vendor_id = identity.adapter_vendor_id,
            .adapter_device_id = identity.adapter_device_id,
            .native_runtime_name = identity.native_runtime_name,
            .native_runtime_backend = identity.native_runtime_backend,
            .native_runtime_registry_id = identity.native_runtime_registry_id,
            .native_runtime_device_id = identity.native_runtime_device_id,
            .native_runtime_authenticated = identity.native_runtime_authenticated};
}
} // namespace

bool SharedIoComputePlan::prepare(SharedIoArenaProvider& provider, const Config& config) {
    return prepare(provider, config, {});
}

bool SharedIoComputePlan::prepare(SharedIoArenaProvider& provider, const Config& config,
                                  std::unique_ptr<SharedIoPreparedProgram> program) {
    if (config.slots == 0 || config.input_bytes_per_slot == 0 || config.output_bytes_per_slot == 0)
        return false;
    if (config.realtime_required && !provider.provider_capabilities().realtime_safe)
        return false;
    // Receipts from an earlier preparation may still wait to be taken, and they
    // borrow its provenance. Everything that can throw therefore happens before
    // the arena or any of that state changes.
    auto identity = provider.provider_identity();
    const auto* service_view = provider.calibration_identity_view();
    auto service_identity = service_view != nullptr ? *service_view : SharedIoProviderIdentity{};
    auto provenance = make_provenance(identity, config.calibration_source_revision);
    std::vector<Pending> pending(config.slots);
    std::vector<Completion> completions(static_cast<std::size_t>(config.slots) * 2 + 1);
    std::vector<std::size_t> receipt_index(config.slots, kLifecycleReceiptCapacity);
    lifecycle_receipts_.reserve(kLifecycleReceiptCapacity);
    if (!arena_.prepare(provider,
                        {.slots = config.slots,
                         .input_bytes_per_slot = config.input_bytes_per_slot,
                         .output_bytes_per_slot = config.output_bytes_per_slot,
                         .storage_kind = config.storage_kind},
                        std::move(program)))
        return false;
    // From here on nothing throws. The new provenance takes effect together
    // with the end of the receipts that borrowed the old one.
    lifecycle_receipts_.clear();
    calibration_provenance_ = std::move(provenance);
    provider_ = &provider;
    calibration_identity_ = config.calibration_identity;
    authenticated_calibration_ = config.authenticated_calibration;
    calibration_max_age_ns_ = config.calibration_max_age_ns;
    provider_identity_snapshot_ = std::move(identity);
    service_identity_snapshot_ = std::move(service_identity);
    service_identity_bound_ = service_view != nullptr;
    provider_authenticated_ = gate_shared_io_provider_identity(provider_identity_snapshot_) ==
                              SharedIoProviderIdentityGate::Authenticated;
    last_calibration_ns_ = 0;
    pending_ = std::move(pending);
    completions_ = std::move(completions);
    receipt_index_by_slot_ = std::move(receipt_index);
    completion_read_ = completion_write_ = 0;
    predictor_.reset();
    predictor_.bind_identity(calibration_identity_,
                             provider_identity_snapshot_.native_runtime_registry_id);
    telemetry_ = {};
    lifecycle_receipt_overflow_ = false;
    completion_receipt_overflow_ = false;
    telemetry_.prediction_enabled = predictor_.config().enabled;
    telemetry_.calibration_invalidated =
        authenticated_calibration_ &&
        (!calibration_provenance_.valid() || !service_identity_matches());
    return true;
}

std::optional<SharedIoArena::WriteLease>
SharedIoComputePlan::acquire_input(std::uint64_t sequence, std::uint64_t deadline_ns) noexcept {
    const auto now_ns = monotonic_now_ns();
    telemetry_.last_prediction_refusal = SharedIoPredictionRefusal::None;
    if (authenticated_calibration_ && !lifecycle_receipt_valid()) {
        predictor_.reset();
        telemetry_.calibration_invalidated = true;
        telemetry_.last_prediction_refusal = SharedIoPredictionRefusal::MissingCalibration;
        record_cpu_fallback(SharedIoFallbackReason::CalibrationMissing);
        ++telemetry_.prediction_refusals;
        return std::nullopt;
    }
    if (authenticated_calibration_ && !calibration_identity_.valid()) {
        telemetry_.last_prediction_refusal = SharedIoPredictionRefusal::MissingCalibration;
        record_cpu_fallback(SharedIoFallbackReason::CalibrationMissing);
        ++telemetry_.prediction_refusals;
        return std::nullopt;
    }
    if (authenticated_calibration_ && !service_identity_matches()) {
        invalidate_calibration();
        telemetry_.last_prediction_refusal = SharedIoPredictionRefusal::MissingCalibration;
        record_cpu_fallback(SharedIoFallbackReason::CalibrationMissing);
        ++telemetry_.prediction_refusals;
        return std::nullopt;
    }
    if (authenticated_calibration_ && provider_ != nullptr && provider_->device_lost()) {
        invalidate_calibration();
        telemetry_.last_prediction_refusal = SharedIoPredictionRefusal::MissingCalibration;
        record_cpu_fallback(SharedIoFallbackReason::CalibrationMissing);
        ++telemetry_.prediction_refusals;
        return std::nullopt;
    }
    if (authenticated_calibration_ &&
        (!provider_authenticated_ || !calibration_provenance_.valid() || provider_ == nullptr)) {
        telemetry_.last_prediction_refusal = SharedIoPredictionRefusal::MissingCalibration;
        record_cpu_fallback(SharedIoFallbackReason::CalibrationMissing);
        ++telemetry_.prediction_refusals;
        return std::nullopt;
    }
    if (authenticated_calibration_ && calibration_max_age_ns_ != 0 && last_calibration_ns_ != 0 &&
        (now_ns < last_calibration_ns_ ||
         now_ns - last_calibration_ns_ > calibration_max_age_ns_)) {
        telemetry_.last_prediction_refusal = SharedIoPredictionRefusal::StaleCalibration;
        record_cpu_fallback(SharedIoFallbackReason::CalibrationStale);
        ++telemetry_.prediction_refusals;
        ++telemetry_.stale_calibration_rows;
        return std::nullopt;
    }
    const auto estimate = predictor_.estimate();
    if (deadline_ns != 0 && !predictor_.admit(now_ns, deadline_ns)) {
        telemetry_.last_prediction_refusal =
            deadline_ns <= now_ns ? SharedIoPredictionRefusal::DeadlineExpired
            : !estimate.ready     ? SharedIoPredictionRefusal::MissingCalibration
                                  : SharedIoPredictionRefusal::BoundExceeded;
        record_cpu_fallback(SharedIoFallbackReason::PredictionRefused);
        ++telemetry_.prediction_refusals;
        return std::nullopt;
    }
    if (authenticated_calibration_ && lifecycle_receipts_.size() >= kLifecycleReceiptCapacity) {
        lifecycle_receipt_overflow_ = true;
        predictor_.reset();
        telemetry_.calibration_invalidated = true;
        ++telemetry_.invalid_calibration_rows;
        telemetry_.last_prediction_refusal = SharedIoPredictionRefusal::MissingCalibration;
        record_cpu_fallback(SharedIoFallbackReason::CalibrationMissing);
        ++telemetry_.prediction_refusals;
        return std::nullopt;
    }
    auto lease = arena_.grant_write(sequence);
    if (!lease)
        return std::nullopt;
    if (lease->token.slot >= pending_.size()) {
        arena_.discard(lease->token);
        return std::nullopt;
    }
    const auto predicted_ns = estimate.ready ? estimate.conservative_ns : 0;
    auto admitted = SubmitToken::admit(lease->token, deadline_ns);
    admitted.worker_ns = now_ns;
    admitted.predicted_ns = predicted_ns;
    pending_[lease->token.slot] = Pending{.token = admitted, .state = Pending::State::Acquired};
    if (lifecycle_receipts_.size() < kLifecycleReceiptCapacity) {
        LifecycleReceipt receipt;
        receipt.generation = lease->token.preparation_epoch;
        receipt.sequence = lease->token.stream_sequence;
        receipt.worker_ns = static_cast<std::int64_t>(now_ns);
        receipt.calibration_identity = calibration_identity_;
        receipt.provider_authenticated = provider_authenticated_;
        receipt.provenance_ref = &calibration_provenance_;
        receipt.predicted_ns = predicted_ns;
        lifecycle_receipts_.push_back(receipt);
        receipt_index_by_slot_[lease->token.slot] = lifecycle_receipts_.size() - 1;
    } else {
        // No receipt belongs to this generation. A reused sequence in the
        // same epoch must never update the slot's last recorded generation.
        receipt_index_by_slot_[lease->token.slot] = kLifecycleReceiptCapacity;
        lifecycle_receipt_overflow_ = true;
        telemetry_.calibration_invalidated = true;
    }
    std::size_t active = 0;
    for (const auto& item : pending_)
        active += item.state == Pending::State::Acquired || item.state == Pending::State::Submitted;
    telemetry_.high_water_in_flight =
        std::max<std::uint64_t>(telemetry_.high_water_in_flight, active);
    return lease;
}

SharedIoComputePlan::Pending* SharedIoComputePlan::matching(const SubmitToken& token,
                                                            Pending::State state) noexcept {
    if (token.slot.slot >= pending_.size())
        return nullptr;
    auto& pending = pending_[token.slot.slot];
    if (pending.state != state || pending.token.slot != token.slot)
        return nullptr;
    // Legacy {slot, deadline} callers omit the ticket on submit/cancel.
    // A completion always carries the plan's full admission ticket.
    if (token.ticket != pending.token.ticket &&
        !(state == Pending::State::Acquired && token.ticket == SlotTicket{}))
        return nullptr;
    return &pending;
}

bool SharedIoComputePlan::submit(const SubmitToken& token) noexcept {
    auto* pending = matching(token, Pending::State::Acquired);
    if (!pending)
        return false;
    if (!arena_.publish_written({token.slot})) {
        (void)cancel(token);
        return false;
    }
    const auto started = std::chrono::steady_clock::now();
    const auto submitted_ns = monotonic_now_ns();
    if (!arena_.submit(token.slot)) {
        // The arena owns rollback, including any busy inbox reservation.
        pending->state = Pending::State::Idle;
        if (auto* receipt = receipt_for(token.slot))
            receipt->discarded = true;
        return false;
    }
    // Only the serialized drain observes terminals, even if the provider
    // published synchronously inside submit().
    pending->token.submitted_ns = submitted_ns;
    pending->state = Pending::State::Submitted;
    telemetry_.encode_submit_ns +=
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - started)
                                       .count());
    if (auto* receipt = receipt_for(token.slot))
        receipt->submit_ns =
            static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
    if (auto* receipt = receipt_for(token.slot))
        receipt->synchronized = receipt->worker_ns > 0 && receipt->submit_ns >= receipt->worker_ns;
    return true;
}

bool SharedIoComputePlan::cancel(const SubmitToken& token) noexcept {
    auto* pending = matching(token, Pending::State::Acquired);
    if (!pending || !arena_.discard(token.slot))
        return false;
    pending->state = Pending::State::Idle;
    if (auto* receipt = receipt_for(token.slot))
        receipt->discarded = true;
    return true;
}

bool SharedIoComputePlan::reprime_when_quiescent(SharedIoHistoryPolicy history) noexcept {
    if (!prepared() || completion_read_ != completion_write_ || !arena_.quiescent())
        return false;
    arena_.begin_retirement();
    if (!arena_.reset_when_quiescent(history))
        return false;
    std::fill(pending_.begin(), pending_.end(), Pending{});
    completion_read_ = completion_write_ = 0;
    predictor_.reset();
    last_calibration_ns_ = 0;
    telemetry_ = {};
    telemetry_.prediction_enabled = predictor_.config().enabled;
    return true;
}

void SharedIoComputePlan::on_terminal(void* context, const SharedIoSlotLedger::SlotToken& token,
                                      SharedIoArena::CompletionStatus status) noexcept {
    static_cast<SharedIoComputePlan*>(context)->record_terminal(token, status);
}

bool SharedIoComputePlan::enqueue_pending_completion(Pending& entry) noexcept {
    if (entry.state != Pending::State::TerminalPending || !entry.completion)
        return false;
    const auto next = (completion_write_ + 1) % completions_.size();
    if (next == completion_read_)
        return false;
    completions_[completion_write_] = *entry.completion;
    completion_write_ = next;
    entry.state = Pending::State::TerminalQueued;
    return true;
}

void SharedIoComputePlan::enqueue_pending_completions() noexcept {
    // A queued terminal pins its slot until pop and disposition. The ring
    // holds twice the slot count, so ordinary drains never need a linear scan.
    if (!completion_receipt_overflow_)
        return;
    // A terminal callback is one-shot. Retain any record that met a full ring
    // and reconstruct it after the consumer creates space, without releasing
    // the physical slot in the meantime.
    for (auto& entry : pending_) {
        (void)enqueue_pending_completion(entry);
    }
}

void SharedIoComputePlan::record_terminal(const SharedIoSlotLedger::SlotToken& token,
                                          SharedIoArena::CompletionStatus status) noexcept {
    if (token.slot >= pending_.size())
        return;
    auto& entry = pending_[token.slot];
    if (entry.state != Pending::State::Submitted || entry.token.slot != token)
        return;
    Completion completion{entry.token, status, false};
    if (provider_)
        completion.gpu_elapsed_available =
            provider_->gpu_elapsed_ns(token, completion.gpu_elapsed_ns);
    entry.completion = completion;
    entry.state = Pending::State::TerminalPending;
    if (auto* receipt = receipt_for(token)) {
        receipt->terminal = true;
        receipt->terminal_success = status == SharedIoArena::CompletionStatus::RetiredSuccess;
        receipt->terminal_ns =
            static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
    }
    if (completion.gpu_elapsed_available) {
        telemetry_.gpu_elapsed_ns += completion.gpu_elapsed_ns;
        ++telemetry_.gpu_timestamp_samples;
        telemetry_.gpu_timing_available = true;
    }
    if (auto* receipt = receipt_for(token)) {
        receipt->gpu_timestamp_available = completion.gpu_elapsed_available;
        if (completion.gpu_elapsed_available)
            receipt->gpu_elapsed_ns = static_cast<std::int64_t>(completion.gpu_elapsed_ns);
        receipt->device_lost = status == SharedIoArena::CompletionStatus::RetiredFailed &&
                               provider_ != nullptr && provider_->device_lost();
    }
    if (!enqueue_pending_completion(entry)) {
        ++telemetry_.misses;
        completion_receipt_overflow_ = true;
        return;
    }
}

std::size_t SharedIoComputePlan::drain(std::uint64_t now_ns) noexcept {
    return drain_until(now_ns, 0);
}

std::size_t SharedIoComputePlan::drain_until(std::uint64_t now_ns,
                                             std::uint64_t service_deadline_ns) noexcept {
    const auto started = std::chrono::steady_clock::now();
    const auto before = completion_write_;
    enqueue_pending_completions();
    arena_.drain_completions({this, &SharedIoComputePlan::on_terminal}, service_deadline_ns);
    const auto receipt_service_ns = monotonic_now_ns();
    const auto observed_now_ns =
        service_deadline_ns == 0
            ? now_ns
            : static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count());
    std::size_t count = 0;
    auto cursor = before;
    while (cursor != completion_write_) {
        auto& completion = completions_[cursor];
        if (auto* receipt = receipt_for(completion.token.slot))
            receipt->service_ns =
                receipt_service_ns == 0 ? -1 : static_cast<std::int64_t>(receipt_service_ns);
        completion.late =
            completion.token.deadline_ns != 0 && observed_now_ns > completion.token.deadline_ns;
        if (completion.late)
            if (auto* receipt = receipt_for(completion.token.slot))
                receipt->late = true;
        if (completion.late)
            ++telemetry_.late_completions;
        ++count;
        cursor = (cursor + 1) % completions_.size();
    }
    telemetry_.completion_wall_ns +=
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - started)
                                       .count());
    return count;
}

std::optional<SharedIoComputePlan::Completion> SharedIoComputePlan::pop_completion() noexcept {
    if (completion_read_ == completion_write_)
        return std::nullopt;
    auto value = completions_[completion_read_];
    if (auto* pending = matching(value.token, Pending::State::TerminalQueued))
        pending->state = Pending::State::TerminalDelivered;
    if (auto* receipt = receipt_for(value.token.slot))
        receipt->delivery_ns =
            static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
    if (auto* receipt = receipt_for(value.token.slot)) {
        receipt->visible_ns = receipt->delivery_ns;
        receipt->synchronized = receipt->worker_ns > 0 &&
                                receipt->submit_ns >= receipt->worker_ns &&
                                receipt->terminal_ns >= receipt->submit_ns &&
                                receipt->visible_ns >= receipt->terminal_ns;
    }
    completion_read_ = (completion_read_ + 1) % completions_.size();
    return value;
}

SharedIoComputePlan::LifecycleReceipt*
SharedIoComputePlan::receipt_for(const SharedIoSlotLedger::SlotToken& token) noexcept {
    if (token.slot >= receipt_index_by_slot_.size())
        return nullptr;
    const auto index = receipt_index_by_slot_[token.slot];
    if (index >= lifecycle_receipts_.size())
        return nullptr;
    auto& receipt = lifecycle_receipts_[index];
    return receipt.generation == token.preparation_epoch &&
                   receipt.sequence == token.stream_sequence
               ? &receipt
               : nullptr;
}

std::optional<SharedIoArena::OutputLease>
SharedIoComputePlan::acquire_output(const Completion& completion) noexcept {
    if (completion.status != SharedIoArena::CompletionStatus::RetiredSuccess ||
        !matching(completion.token, Pending::State::TerminalDelivered))
        return std::nullopt;
    // Only one slot per sequence can be live. Check the full token above
    // before the epoch/sequence lookup consumes that slot.
    auto lease =
        arena_.acquire_output(completion.token.ticket.generation, completion.token.ticket.sequence);
    if (lease)
        if (auto* receipt = receipt_for(completion.token.slot))
            receipt->output_acquired = true;
    return lease;
}

bool SharedIoComputePlan::expire_delivery(const Completion& completion) noexcept {
    if (!matching(completion.token, Pending::State::TerminalDelivered)) {
        // A legacy submitter only has {slot, deadline} until pop supplies
        // a full ticket. Derive that ticket for in-flight expiry alone.
        const auto& token = completion.token;
        const auto submitted = token.ticket == SlotTicket{}
                                   ? SubmitToken::admit(token.slot, token.deadline_ns)
                                   : token;
        if (!matching(submitted, Pending::State::Submitted))
            return false;
    }
    const bool expired = arena_.expire_delivery(completion.token.slot);
    if (expired)
        if (auto* receipt = receipt_for(completion.token.slot))
            receipt->stale = receipt->discarded = true;
    return expired;
}

bool SharedIoComputePlan::discard_completion(const Completion& completion) noexcept {
    auto* pending = matching(completion.token, Pending::State::TerminalDelivered);
    if (!pending || !arena_.discard(completion.token.slot))
        return false;
    pending->state = Pending::State::Idle;
    if (auto* receipt = receipt_for(completion.token.slot))
        receipt->discarded = true;
    return true;
}

bool SharedIoComputePlan::release_output(const SharedIoArena::ReleaseRecord& record) noexcept {
    const bool released = arena_.release_output(record);
    if (released) {
        pending_[record.token.slot].state = Pending::State::Idle;
        if (auto* receipt = receipt_for(record.token)) {
            receipt->output_released = true;
            record_calibration(*receipt);
        }
    }
    return released;
}

void SharedIoComputePlan::record_calibration(LifecycleReceipt& receipt) noexcept {
    if (provider_ != nullptr && provider_->device_lost())
        receipt.device_lost = true;
    // Keep the original provenance for diagnosis, but never train on a row
    // released after the prepared device has been replaced or lost.
    if (authenticated_calibration_) {
        if (receipt.device_lost || !service_identity_matches()) {
            receipt.provider_authenticated = false;
            invalidate_calibration();
        }
    }
    if (lifecycle_receipt_overflow_ || completion_receipt_overflow_) {
        telemetry_.calibration_invalidated = true;
        ++telemetry_.invalid_calibration_rows;
        return;
    }
    if (calibration_max_age_ns_ != 0 && receipt.terminal_ns > 0) {
        const auto now = monotonic_now_ns();
        const auto terminal = static_cast<std::uint64_t>(receipt.terminal_ns);
        if (now < terminal || now - terminal > calibration_max_age_ns_) {
            receipt.stale = true;
            ++telemetry_.stale_calibration_rows;
        }
        last_calibration_ns_ = terminal;
    }
    SharedIoCalibrationObservation observation;
    observation.identity = receipt.calibration_identity;
    observation.provenance_ref = receipt.provenance_ref;
    observation.generation = receipt.generation;
    observation.sequence = receipt.sequence;
    observation.worker_ns =
        receipt.worker_ns > 0 ? static_cast<std::uint64_t>(receipt.worker_ns) : 0;
    observation.submitted_ns =
        receipt.submit_ns > 0 ? static_cast<std::uint64_t>(receipt.submit_ns) : 0;
    observation.terminal_ns =
        receipt.terminal_ns > 0 ? static_cast<std::uint64_t>(receipt.terminal_ns) : 0;
    observation.visible_ns =
        receipt.visible_ns > 0 ? static_cast<std::uint64_t>(receipt.visible_ns) : 0;
    observation.predicted_ns = receipt.predicted_ns;
    observation.provider_authenticated = receipt.provider_authenticated;
    observation.terminal_success = receipt.terminal_success;
    observation.late = receipt.late;
    observation.stale = receipt.stale;
    observation.discarded = receipt.discarded;
    observation.device_lost = receipt.device_lost;
    observation.output_acquired = receipt.output_acquired;
    observation.output_released = receipt.output_released;
    observation.lifecycle_valid = lifecycle_receipt_valid();
    if (!authenticated_calibration_) {
        if (receipt.terminal_success && receipt.submit_ns > 0 &&
            receipt.terminal_ns >= receipt.submit_ns) {
            predictor_.observe_execution(
                static_cast<std::uint64_t>(receipt.terminal_ns - receipt.submit_ns),
                receipt.predicted_ns);
            telemetry_.prediction_samples = predictor_.estimate().samples;
            telemetry_.prediction_underestimates = predictor_.estimate().underestimates;
        }
        return;
    }
    if (!predictor_.observe(observation)) {
        ++telemetry_.invalid_calibration_rows;
        telemetry_.rejected_calibration_rows = predictor_.estimate().rejected_observations;
        return;
    }
    telemetry_.prediction_samples = predictor_.estimate().samples;
    telemetry_.prediction_underestimates = predictor_.estimate().underestimates;
    ++telemetry_.calibration_rows;
    if (observation.underestimates())
        receipt.predictor_underestimate = true;
    last_calibration_ns_ = observation.terminal_ns;
}

bool SharedIoComputePlan::service_identity_matches() const noexcept {
    if (!authenticated_calibration_ || !provider_ || !service_identity_bound_)
        return !authenticated_calibration_;
    const auto* current = provider_->calibration_identity_view();
    return current != nullptr && same_provider_identity(*current, service_identity_snapshot_) &&
           same_provider_identity(*current, provider_identity_snapshot_);
}

void SharedIoComputePlan::invalidate_calibration() noexcept {
    predictor_.reset();
    telemetry_.prediction_samples = 0;
    telemetry_.prediction_underestimates = 0;
    telemetry_.calibration_invalidated = true;
}

} // namespace pulp::gpu_audio::detail
