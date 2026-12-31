// VST3 Adapter implementation
// Uses SingleComponentEffect pattern: combined processor + controller
// Parameters are registered with the VST3 parameter system and synced
// with the Pulp StateStore during processing

#include <pulp/format/vst3_contract_view.hpp>
#include <pulp/runtime/trace.hpp>
#include <pulp/format/vst3_adapter.hpp>
#include <pulp/state/midi_learn_engine.hpp>
#include <pulp/format/editor_prewarm.hpp>
#include <pulp/format/adapter_boundary.hpp>
#include <pulp/format/detail/editor_environment.hpp>
#include <pulp/format/detail/midi_out_offset.hpp>
#include <pulp/format/detail/playhead_diff.hpp>
#include <pulp/format/detail/vst3_bus_layout.hpp>
#include <pulp/format/detail/vst3_frame_rate.hpp>
#include <pulp/format/detail/vst3_midi_mapping.hpp>
#include <pulp/format/detail/vst3_program_list.hpp>
#include <pulp/format/detail/utf16_to_utf8.hpp>
#include <pulp/midi/message.hpp>
#include <pulp/format/max_block_contract.hpp>
#include <pulp/format/mpe_expression.hpp>
#include <pulp/format/plugin_state_io.hpp>
#include <pulp/format/parameter_text.hpp>
#include <pulp/format/quirk_apply.hpp>
#include <pulp/format/ara.hpp>
#include <pulp/signal/scoped_flush_denormals.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/runtime/trace_session.hpp>
#include <pulp/runtime/scoped_no_alloc.hpp>
#include <pluginterfaces/vst/ivstparameterchanges.h>
#include <pluginterfaces/vst/ivsteditcontroller.h>
#include <pluginterfaces/vst/ivsthostapplication.h>
#include <pluginterfaces/base/ustring.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <span>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pulp/runtime/plugin_instance_hooks.hpp>

namespace pulp::format::vst3 {

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

// IHostApplication::getName as UTF-8, or empty when the host gives none.
std::string host_application_name(FUnknown* context) {
    if (!context)
        return {};
    FUnknownPtr<IHostApplication> host_app(context);
    if (!host_app)
        return {};
    String128 name{};
    if (host_app->getName(name) != kResultOk)
        return {};
    return pulp::format::detail::utf16_to_utf8(name, 128);
}

// Opt-in diagnostics for a host that stalls while instantiating a VST3. The
// existing process-wide tracing session is the switch and sink, so the default
// path does no getenv, clock, or logging work of its own.
class StartupTraceScope {
  public:
    explicit StartupTraceScope(const char* operation)
        : operation_(operation), enabled_(runtime::Tracing::active()) {
        if (enabled_) {
            start_ = std::chrono::steady_clock::now();
            mark("begin");
        }
    }

    void mark(const char* stage) const {
        if constexpr (runtime::kTracingEnabled) {
            if (!enabled_)
                return;
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now() - start_)
                                     .count();
            PULP_TRACE_INSTANT_ARGS("lifecycle", "vst3_startup_stage", "operation", operation_,
                                    "stage", stage, "elapsed_us", elapsed);
        }
    }

    ~StartupTraceScope() {
        if (enabled_)
            mark("end");
    }

  private:
    const char* operation_;
    std::chrono::steady_clock::time_point start_;
    bool enabled_ = false;
};

// Per-note expression types Pulp's VST3 adapter declares to the host when the
// plug-in opts into MPE. The mapping VST3 type -> MPE dimension is a independent
// choice derived from the VST3 note-expression value ranges (ivstnoteexpression.h)
// and the MPE spec's three per-note axes (pitch bend, pressure, timbre):
//
//   kTuningTypeID     -> per-note pitch bend  (VST3 plain = 240*(norm-0.5) st)
//   kVolumeTypeID     -> per-note pressure    (loudness axis -> channel pressure)
//   kBrightnessTypeID -> per-note timbre      (CC74, the MPE timbre controller)
//   kPanTypeID        -> declared for host completeness; not an MPE axis, so it
//                        is accepted but not routed into the sidecar.
//
// The host queries these via getNoteExpressionInfo(); process() consumes the
// matching kNoteExpressionValueEvent stream.
struct NoteExprTypeEntry {
    NoteExpressionTypeID type_id;
    const char* title;
    const char* short_title;
    const char* units;
    NoteExpressionValue default_value;  // normalized [0,1]
    bool bipolar;
};

constexpr std::array<NoteExprTypeEntry, 4> kNoteExprTypes{{
    {kTuningTypeID,     "Tuning",     "Tun", "semitones", 0.5, true},
    {kVolumeTypeID,     "Volume",     "Vol", "",          1.0, false},
    {kBrightnessTypeID, "Brightness", "Brt", "",          0.5, false},
    {kPanTypeID,        "Pan",        "Pan", "",          0.5, true},
}};

// Convert a normalized VST3 tuning value to a signed semitone offset.
// ivstnoteexpression.h: plain = 240 * (norm - 0.5), so the full [0,1] range
// spans -120 .. +120 semitones (ten octaves either way), 0.5 == no detune.
inline double vst3_tuning_norm_to_semitones(double norm) {
    return 240.0 * (std::clamp(norm, 0.0, 1.0) - 0.5);
}

// True iff `id` is one of the note-expression types this adapter declares.
inline bool is_declared_note_expr_type(NoteExpressionTypeID id) {
    for (const auto& entry : kNoteExprTypes) {
        if (entry.type_id == id) return true;
    }
    return false;
}

// Decode the host's VST3 process context into Pulp's neutral ProcessContext and
// raise this block's transport change flags.
//
// `playhead_prev` is the adapter's previous-block transport snapshot and is
// advanced in place, so a first block after construction raises no spurious
// change flags. A host that supplies no process context leaves every transport
// field at its ProcessContext default; only the change-flag diff still runs.
pulp::format::ProcessContext
build_process_context(const ProcessData& data, const ProcessSetup& setup, int32 num_samples,
                      pulp::format::detail::PlayheadSnapshot& playhead_prev,
                      bool timing_discontinuity, bool timing_block_skipped) {
    pulp::format::ProcessContext ctx;
    ctx.sample_rate = setup.sampleRate;
    ctx.num_samples = num_samples;
    ctx.process_mode = setup.processMode == Steinberg::Vst::kOffline
        ? pulp::format::ProcessMode::Offline
        : pulp::format::ProcessMode::Realtime;
    ctx.render_speed_hint = ctx.process_mode == pulp::format::ProcessMode::Offline
        ? pulp::format::RenderSpeedHint::FasterThanRealtime
        : pulp::format::RenderSpeedHint::Realtime;
    if (data.processContext) {
        const auto* pc = data.processContext;
        const uint32_t state = pc->state;
        ctx.is_playing = (state & Steinberg::Vst::ProcessContext::kPlaying) != 0;
        ctx.is_recording = (state & Steinberg::Vst::ProcessContext::kRecording) != 0;
        ctx.position_samples = pc->projectTimeSamples;
        ctx.transport_validity.set(pulp::format::TransportField::Playing);
        ctx.transport_validity.set(pulp::format::TransportField::Recording);
        ctx.transport_validity.set(pulp::format::TransportField::Looping);
        // Unlike the optional musical fields below, projectTimeSamples is a
        // required ProcessContext member whenever the host supplies a context.
        ctx.transport_validity.set(pulp::format::TransportField::SamplePosition);
        if (state & Steinberg::Vst::ProcessContext::kTempoValid) {
            ctx.tempo_bpm = pc->tempo;
            ctx.transport_validity.set(pulp::format::TransportField::Tempo);
        }
        if (state & Steinberg::Vst::ProcessContext::kProjectTimeMusicValid) {
            ctx.position_beats = pc->projectTimeMusic;
            ctx.transport_validity.set(pulp::format::TransportField::BeatPosition);
        }
        if (state & Steinberg::Vst::ProcessContext::kTimeSigValid) {
            ctx.time_sig_numerator = pc->timeSigNumerator;
            ctx.time_sig_denominator = pc->timeSigDenominator;
            ctx.transport_validity.set(pulp::format::TransportField::TimeSignature);
        }

        // kCycleValid covers cycleStartMusic + cycleEndMusic; kCycleActive
        // indicates the host is currently looping. Both must be set for
        // the loop range to be meaningful.
        ctx.is_looping = (state & Steinberg::Vst::ProcessContext::kCycleActive) != 0;
        if (state & Steinberg::Vst::ProcessContext::kCycleValid) {
            ctx.loop_start_beats = pc->cycleStartMusic;
            ctx.loop_end_beats = pc->cycleEndMusic;
            ctx.transport_validity.set(pulp::format::TransportField::LoopRange);
        }

        // Host clock for video sync.
        if (state & Steinberg::Vst::ProcessContext::kSystemTimeValid) {
            ctx.host_time_ns = pc->systemTime;
            ctx.transport_validity.set(pulp::format::TransportField::HostTime);
        }

        // SMPTE frame rate enum. VST3 reports it as an integer
        // framesPerSecond plus pulldown / drop flags. Map the documented
        // combinations from the VST3 FrameRate docs onto Pulp's enum.
        if (state & Steinberg::Vst::ProcessContext::kSmpteValid) {
            const auto fps = pc->frameRate.framesPerSecond;
            const auto fr_flags = pc->frameRate.flags;
            const bool pulldown =
                (fr_flags & Steinberg::Vst::FrameRate::kPullDownRate) != 0;
            const bool drop =
                (fr_flags & Steinberg::Vst::FrameRate::kDropRate) != 0;
            // Mapping table is extracted to vst3_frame_rate.hpp so it is
            // unit-testable without pulling the Steinberg VST3 SDK into
            // the test binary. Critically, 59.94 (= 60 + pulldown) MUST
            // NOT map to fps_60 — that bug broke SMPTE math in plugins
            // that trust ctx.frame_rate.
            ctx.frame_rate = pulp::format::detail::vst3_frame_rate(
                static_cast<int>(fps), pulldown, drop);
            ctx.transport_validity.set(pulp::format::TransportField::FrameRate);
        }

        // Quarter-note position of the last bar start.
        if (state & Steinberg::Vst::ProcessContext::kBarPositionValid)
            pulp::format::detail::set_host_bar_start(ctx, pc->barPositionMusic);

        // Derive the bar index from position_beats + time-sig.
        // `barPositionMusic` is a position, not an index, and deriving matches
        // `ProcessContext::bar` on the AU path.
        if (ctx.has_transport(pulp::format::TransportField::BeatPosition) &&
            ctx.has_transport(pulp::format::TransportField::TimeSignature)) {
            ctx.transport_validity.set(pulp::format::TransportField::Bar,
                                       pulp::format::detail::derive_bar_from_beats(ctx));
        }
    }

    // Diff against the previous block to populate the transport change flags.
    pulp::format::detail::compute_playhead_changes(
        ctx, playhead_prev, pulp::format::detail::TransportDiffMode::FieldValidity);

    // Neutral timing facts: continousTimeSamples (when kContTimeValid) is the
    // steady clock and projectTimeSamples the transport. VST3 reports no
    // playback rate. A skipped block is a discontinuity only when there is no
    // steady clock to measure it.
    const auto* pc = data.processContext;
    ctx.timing = pulp::format::vst3_process_timing(pc != nullptr, pc ? pc->state : 0u,
                                                   pc ? pc->projectTimeSamples : 0,
                                                   pc ? pc->continousTimeSamples : 0, false, false);
    ctx.timing.discontinuity =
        timing_discontinuity || (timing_block_skipped && !ctx.timing.has_steady_sample);
    return ctx;
}

// Bridge the processor's outbound MIDI back to the host's event list.
//
// Notes travel as VST3's first-class kNoteOnEvent / kNoteOffEvent. Every other
// channel-voice message crosses as a single kLegacyMIDICCOutEvent, whose
// `controlNumber` selects which message it carries: 0..127 are ordinary CC
// numbers and the Vst::ControllerNumbers extras name the rest (kAfterTouch,
// kPitchBend, kCtrlPolyPressure, kCtrlProgramChange). `value` / `value2` are
// per-message, documented in ivstmidicontrollers.h and mirrored below.
//
// Direction matters and is asymmetric: inbound controllers reach the plug-in as
// *parameter changes* via IMidiMapping (detail/vst3_midi_mapping.hpp), because
// VST3 has no inbound raw-CC event. Outbound has no such indirection — the
// event goes straight onto data.outputEvents from the processor, exactly like a
// note (see the SDK's own legacymidiccout sample).
void write_midi_output(const ProcessData& data, const midi::MidiBuffer& midi_out) {
    if (!data.outputEvents || midi_out.empty()) return;
    for (const auto& me : midi_out) {
        Event evt{};
        // Shared cross-format outbound-offset contract (offset N in -> N out;
        // see detail/midi_out_offset.hpp + test_midi_out_offset_parity.cpp).
        evt.sampleOffset =
            pulp::format::detail::vst3_output_offset(me.sample_offset);
        if (me.is_note_on()) {
            evt.type = Event::kNoteOnEvent;
            evt.noteOn.channel = me.channel();
            evt.noteOn.pitch = me.note();
            evt.noteOn.velocity = me.velocity() / 127.0f;
            data.outputEvents->addEvent(evt);
            continue;
        }
        if (me.is_note_off()) {
            evt.type = Event::kNoteOffEvent;
            evt.noteOff.channel = me.channel();
            evt.noteOff.pitch = me.note();
            evt.noteOff.velocity = me.velocity() / 127.0f;
            data.outputEvents->addEvent(evt);
            continue;
        }

        // A two- or three-byte channel-voice message. Anything shorter (a bare
        // realtime byte) has no LegacyMIDICCOutEvent representation.
        const auto* bytes = me.data();
        if (bytes == nullptr || me.size() < 2)
            continue;
        const auto status = static_cast<uint8_t>(bytes[0] & 0xF0u);
        const auto data1 = static_cast<uint8_t>(bytes[1] & 0x7Fu);
        const auto data2 = me.size() > 2 ? static_cast<uint8_t>(bytes[2] & 0x7Fu) : uint8_t{0};

        uint8_t control_number = 0;
        int8_t value = 0;
        int8_t value2 = 0;
        switch (status) {
        case 0xA0: // Poly key pressure: value = key, value2 = pressure.
            control_number = static_cast<uint8_t>(kCtrlPolyPressure);
            value = static_cast<int8_t>(data1);
            value2 = static_cast<int8_t>(data2);
            break;
        case 0xB0: // Control change: the CC number IS the control number.
            control_number = data1;
            value = static_cast<int8_t>(data2);
            break;
        case 0xC0: // Program change: value only.
            control_number = static_cast<uint8_t>(kCtrlProgramChange);
            value = static_cast<int8_t>(data1);
            break;
        case 0xD0: // Channel pressure: value only.
            control_number = static_cast<uint8_t>(kAfterTouch);
            value = static_cast<int8_t>(data1);
            break;
        case 0xE0: // Pitch bend: value = LSB, value2 = MSB (14-bit).
            control_number = static_cast<uint8_t>(kPitchBend);
            value = static_cast<int8_t>(data1);
            value2 = static_cast<int8_t>(data2);
            break;
        default:
            // SysEx and system-common messages are not carried here; SysEx
            // would need a kDataEvent with host-visible payload lifetime.
            continue;
        }
        evt.type = Event::kLegacyMIDICCOutEvent;
        evt.midiCCOut.controlNumber = control_number;
        evt.midiCCOut.channel = static_cast<int8_t>(me.channel());
        evt.midiCCOut.value = value;
        evt.midiCCOut.value2 = value2;
        data.outputEvents->addEvent(evt);
    }
}

inline void resize_sample_scratch(std::vector<std::vector<float>>& scratch,
                                  int channels,
                                  int frames) {
    const auto channel_count = channels > 0 ? static_cast<std::size_t>(channels) : 0u;
    const auto frame_count = frames > 0 ? static_cast<std::size_t>(frames) : 0u;
    scratch.resize(channel_count);
    for (auto& channel : scratch)
        channel.assign(frame_count, 0.0f);
}

}  // namespace

PulpVst3Processor::PulpVst3Processor(ProcessorFactory factory)
    : factory_(factory)
{
    // Tracing attachment is now the RAII `tracing_` member (declared in the
    // header) rather than a hand-balanced attach/detach pair: an early return
    // on any future destroy path would have leaked the attachment, and a leaked
    // attachment means the .pftrace is never flushed — the capture silently
    // produces nothing. No-op unless PULP_TRACING=ON.

    // Ask the host for exactly the ProcessContext fields
    // build_process_context() decodes. The base class already advertises
    // IProcessContextRequirements and answers from this member, which
    // defaults to an empty mask -- i.e. "send me nothing" -- so assigning it
    // is what turns the inherited interface into a real request. Set here
    // rather than in initialize() because the host may latch the answer any
    // time after construction, and an empty first answer cannot be revised:
    // the SDK specifies the value is read once before setActive and "cannot
    // be changed afterwards".
    processContextRequirements = kProcessContextRequirements;
}

PulpVst3Processor::~PulpVst3Processor() {
    terminate_contract_views();
}

void PulpVst3Processor::forget_contract_view(ContractPlugView* view) {
    contract_views_.erase(std::remove(contract_views_.begin(), contract_views_.end(), view),
                          contract_views_.end());
}

void PulpVst3Processor::terminate_contract_views() {
    auto views = std::move(contract_views_);
    contract_views_.clear();
    // Closing an editor ends its gestures, and the host may release any of
    // these views in that callback.
    for (auto* view : views)
        view->addRef();
    for (auto* view : views)
        view->owner_terminated();
    for (auto* view : views)
        view->release();
}

bool PulpVst3Processor::contract_host_action(const HostActionRequest& request) {
    if (request.action != HostAction::mark_state_dirty)
        return false;
    state_keeper_.change_reported();
    if (componentHandler == nullptr)
        return false;
    Steinberg::FUnknownPtr<Steinberg::Vst::IComponentHandler2> handler(componentHandler);
    return handler && handler->setDirty(true) == Steinberg::kResultOk;
}

tresult PLUGIN_API PulpVst3Processor::queryInterface(const TUID iid, void** obj) {
    // Expose the interfaces this subclass adds on top of SingleComponentEffect
    // (IMidiMapping for MIDI controllers, INoteExpressionController for per-note
    // expression), then delegate everything else to the base so its IComponent /
    // IAudioProcessor / IEditController surface stays intact.
    QUERY_INTERFACE(iid, obj, IMidiMapping::iid, IMidiMapping)
    QUERY_INTERFACE(iid, obj, INoteExpressionController::iid, INoteExpressionController)
    QUERY_INTERFACE(iid, obj, IKeyswitchController::iid, IKeyswitchController)
    // IMidiLearn is offered only when there is an engine to forward to, so a
    // plug-in without MIDI Learn does not advertise it to the host.
    if (processor_ && processor_->midi_learn_engine() &&
        FUnknownPrivate::iidEqual(iid, IMidiLearn::iid)) {
        addRef();
        *obj = static_cast<IMidiLearn*>(this);
        return kResultOk;
    }
    return SingleComponentEffect::queryInterface(iid, obj);
}

tresult PLUGIN_API PulpVst3Processor::onLiveMIDIControllerInput(int32 /*busIndex*/, int16 channel,
                                                                CtrlNumber midiControllerNumber) {
    auto* engine = processor_ ? processor_->midi_learn_engine() : nullptr;
    if (!engine || channel < 0 || channel > 15)
        return kResultFalse;
    state::MidiSource source;
    source.channel = static_cast<uint8_t>(channel);
    if (midiControllerNumber >= 0 && midiControllerNumber < 128) {
        source.kind = state::MidiSourceKind::cc7;
        source.number = static_cast<uint16_t>(midiControllerNumber);
    } else if (midiControllerNumber == kAfterTouch) {
        source.kind = state::MidiSourceKind::channel_pressure;
    } else if (midiControllerNumber == kPitchBend) {
        source.kind = state::MidiSourceKind::pitch_bend;
    } else {
        // Program change and poly pressure carry a second value the host does
        // not report here, so there is no controller to bind.
        return kResultFalse;
    }
    if (!engine->learning())
        return kResultFalse;
    engine->host_reported_controller(source);
    return kResultTrue;
}

int32 PLUGIN_API PulpVst3Processor::getUnitCount() {
    return 1 + static_cast<int32>(param_groups_ ? param_groups_->entries().size() : 0);
}

tresult PLUGIN_API PulpVst3Processor::getUnitInfo(int32 unitIndex, UnitInfo& info) {
    if (unitIndex < 0 || unitIndex >= getUnitCount()) return kResultFalse;
    info = {};
    info.programListId = kNoProgramListId;
    if (unitIndex == 0) {
        info.id = kRootUnitId;
        info.parentUnitId = kNoParentUnitId;
        if (program_list_active_)
            info.programListId = detail::kVst3FactoryProgramListId;
        return kResultOk;
    }
    const auto& group = param_groups_->entries()[static_cast<std::size_t>(unitIndex - 1)];
    info.id = static_cast<UnitID>(group.id);
    info.parentUnitId = group.parent_id == 0
        ? kRootUnitId : static_cast<UnitID>(group.parent_id);
    Steinberg::UString(info.name, 128).fromAscii(group.name.c_str());
    return kResultOk;
}

namespace {

// Copies ASCII/UTF-8 text into a String128.
void write_string128(Steinberg::Vst::String128 out, const std::string& text) {
    Steinberg::UString(out, 128).fromAscii(text.c_str());
}

} // namespace

int32 PLUGIN_API PulpVst3Processor::getProgramListCount() {
    return program_list_active_ ? 1 : 0;
}

tresult PLUGIN_API PulpVst3Processor::getProgramListInfo(int32 listIndex, ProgramListInfo& info) {
    if (!program_list_active_ || listIndex != 0)
        return kResultFalse;
    info = {};
    info.id = detail::kVst3FactoryProgramListId;
    write_string128(info.name, "Factory Presets");
    info.programCount = static_cast<int32>(programs_.size());
    return kResultOk;
}

tresult PLUGIN_API PulpVst3Processor::getProgramName(ProgramListID listId, int32 programIndex,
                                                     String128 name) {
    if (!program_list_active_ || listId != detail::kVst3FactoryProgramListId || programIndex < 0 ||
        static_cast<std::size_t>(programIndex) >= programs_.size())
        return kResultFalse;
    write_string128(name, programs_.name_at(static_cast<std::size_t>(programIndex)));
    return kResultOk;
}

tresult PLUGIN_API PulpVst3Processor::getProgramInfo(ProgramListID listId, int32 programIndex,
                                                     Steinberg::Vst::CString attributeId,
                                                     String128 attributeValue) {
    if (!program_list_active_ || listId != detail::kVst3FactoryProgramListId || programIndex < 0 ||
        static_cast<std::size_t>(programIndex) >= programs_.size() || attributeId == nullptr)
        return kResultFalse;
    // The attribute names are the SDK's PresetAttributes keys.
    if (std::strcmp(attributeId, "Name") == 0) {
        write_string128(attributeValue, programs_.name_at(static_cast<std::size_t>(programIndex)));
        return kResultOk;
    }
    if (std::strcmp(attributeId, "PlugInName") == 0 && processor_) {
        write_string128(attributeValue, processor_->descriptor().name);
        return kResultOk;
    }
    return kResultFalse;
}

tresult PLUGIN_API PulpVst3Processor::hasProgramPitchNames(ProgramListID listId,
                                                           int32 programIndex) {
    if (!program_list_active_ || listId != detail::kVst3FactoryProgramListId || programIndex < 0 ||
        static_cast<std::size_t>(programIndex) >= programs_.size() || !processor_)
        return kResultFalse;
    // Pitch names are the processor's named notes. They do not vary by
    // program, so every program reports them.
    return processor_->note_names().empty() ? kResultFalse : kResultTrue;
}

tresult PLUGIN_API PulpVst3Processor::getProgramPitchName(ProgramListID listId, int32 programIndex,
                                                          int16 midiPitch, String128 name) {
    if (hasProgramPitchNames(listId, programIndex) != kResultTrue)
        return kResultFalse;
    for (const auto& note : processor_->note_names()) {
        if (note.key == midiPitch) {
            write_string128(name, note.name);
            return kResultOk;
        }
    }
    return kResultFalse;
}
UnitID PLUGIN_API PulpVst3Processor::getSelectedUnit() { return selected_unit_; }
tresult PLUGIN_API PulpVst3Processor::selectUnit(UnitID unitId) {
    if (unitId != kRootUnitId && (!param_groups_ || !param_groups_->find(unitId)))
        return kResultFalse;
    selected_unit_ = unitId;
    return kResultOk;
}
tresult PLUGIN_API PulpVst3Processor::getUnitByBus(
    Steinberg::Vst::MediaType, Steinberg::Vst::BusDirection,
    int32, int32, UnitID&) { return kResultFalse; }
tresult PLUGIN_API PulpVst3Processor::setUnitProgramData(int32 listOrUnitId, int32 programIndex,
                                                         IBStream* data) {
    // Factory programs are read-only, so a host cannot replace one with its own
    // data; only a selection (no payload) is honored.
    if (!program_list_active_ || programIndex < 0 ||
        static_cast<std::size_t>(programIndex) >= programs_.size())
        return kResultFalse;
    if (listOrUnitId != detail::kVst3FactoryProgramListId && listOrUnitId != kRootUnitId)
        return kResultFalse;
    if (data != nullptr) {
        char probe;
        int32 read_count = 0;
        if (data->read(&probe, 1, &read_count) == kResultOk && read_count > 0)
            return kResultFalse;
    }
    apply_program(static_cast<std::size_t>(programIndex), false, 0);
    return kResultOk;
}

namespace {

// Entries carry -1 wildcards for port and channel, so one name can cover every
// bus / channel. A request for a specific bus and channel matches an entry that
// names that bus and channel exactly, or wildcards it.
bool note_name_matches(const NoteName& name, int32 busIndex, int16 channel) {
    if (name.port >= 0 && name.port != static_cast<int16_t>(busIndex)) return false;
    if (name.channel >= 0 && name.channel != channel) return false;
    // A key wildcard names no single key, so it cannot become a key switch.
    return name.key >= 0 && name.key <= 127;
}

std::vector<NoteName> matching_note_names(const Processor* processor,
                                          int32 busIndex, int16 channel) {
    if (!processor) return {};
    std::vector<NoteName> matched;
    for (auto& name : processor->note_names()) {
        if (note_name_matches(name, busIndex, channel))
            matched.push_back(std::move(name));
    }
    return matched;
}

}  // namespace

int32 PLUGIN_API PulpVst3Processor::getKeyswitchCount(int32 busIndex,
                                                      int16 channel) {
    return static_cast<int32>(
        matching_note_names(processor_.get(), busIndex, channel).size());
}

tresult PLUGIN_API PulpVst3Processor::getKeyswitchInfo(
    int32 busIndex, int16 channel, int32 keySwitchIndex, KeyswitchInfo& info) {
    const auto matched = matching_note_names(processor_.get(), busIndex, channel);
    if (keySwitchIndex < 0 ||
        static_cast<std::size_t>(keySwitchIndex) >= matched.size())
        return kResultFalse;

    const auto& name = matched[static_cast<std::size_t>(keySwitchIndex)];
    std::memset(&info, 0, sizeof(info));
    // A named note is a key that means something other than its pitch, which is
    // what a host presses before the note it qualifies.
    info.typeId = kNoteOnKeyswitchTypeID;
    Steinberg::UString(info.title, str16BufferSize(String128))
        .fromAscii(name.name.c_str());
    Steinberg::UString(info.shortTitle, str16BufferSize(String128))
        .fromAscii(name.name.c_str());
    // One name, one key: min and max are the same note.
    info.keyswitchMin = name.key;
    info.keyswitchMax = name.key;
    info.keyRemapped = -1;  // no alternate placement on the keyboard
    info.unitId = -1;       // not scoped to a unit
    info.flags = 0;         // reserved by the SDK
    return kResultTrue;
}

bool PulpVst3Processor::is_registered_controller(state::ParamID id) const {
    if (!detail::is_vst3_midi_cc_param(id)) return false;
    const auto index = static_cast<std::size_t>(id - detail::kVst3MidiCcParamBase);
    return index < registered_controller_ids_.size() &&
           registered_controller_ids_[index];
}

tresult PLUGIN_API PulpVst3Processor::getMidiControllerAssignment(
    int32 busIndex, int16 channel, CtrlNumber midiControllerNumber, ParamID& id) {
    // VST3 controllers reach the plug-in only as parameter changes: the host
    // calls this to learn which ParamID a given controller maps to. Decline
    // when this plug-in does not accept MIDI input, when the controller is
    // outside the standard range, or for any bus/channel beyond the single
    // 16-channel MIDI input bus the adapter registers.
    if (!midi_controller_mapping_active_) return kResultFalse;
    if (busIndex != 0) return kResultFalse;
    if (channel < 0 || channel >= detail::kVst3MidiChannels) return kResultFalse;
    if (midiControllerNumber < 0 ||
        midiControllerNumber >= detail::kVst3ControllersPerChannel) {
        return kResultFalse;
    }
    const auto candidate = detail::vst3_midi_cc_param_id(
        static_cast<int>(channel), static_cast<int>(midiControllerNumber));
    // Never hand the host a ParamID that collided with a real plug-in
    // parameter and was therefore NOT registered as a controller. The host
    // owns that ID as an automatable parameter; reporting it as a controller
    // would make the same ID both a parameter and a controller assignment.
    if (!is_registered_controller(candidate)) return kResultFalse;
    id = candidate;
    return kResultTrue;
}

// ── INoteExpressionController ──────────────────────────────────────────────

int32 PLUGIN_API PulpVst3Processor::getNoteExpressionCount(
    int32 busIndex, int16 channel) {
    // Per-note expression only makes sense for an MPE-aware instrument. A
    // plug-in that did not opt in declares zero types, so a host never offers
    // its tracks per-note lanes and process() does no MPE work.
    if (!mpe_.enabled) return 0;
    // Note expression is carried on the single event input bus (index 0). Any
    // other bus has no note-expression surface. The same type set applies to
    // every channel of that bus.
    if (busIndex != 0) return 0;
    if (channel < 0 || channel >= detail::kVst3MidiChannels) return 0;
    return static_cast<int32>(kNoteExprTypes.size());
}

tresult PLUGIN_API PulpVst3Processor::getNoteExpressionInfo(
    int32 busIndex, int16 channel, int32 noteExpressionIndex,
    NoteExpressionTypeInfo& info /*out*/) {
    if (!mpe_.enabled) return kResultFalse;
    if (busIndex != 0) return kResultFalse;
    if (channel < 0 || channel >= detail::kVst3MidiChannels) return kResultFalse;
    if (noteExpressionIndex < 0 ||
        noteExpressionIndex >= static_cast<int32>(kNoteExprTypes.size())) {
        return kResultFalse;
    }

    const auto& entry =
        kNoteExprTypes[static_cast<std::size_t>(noteExpressionIndex)];

    info = NoteExpressionTypeInfo{};
    info.typeId = entry.type_id;
    Steinberg::UString(info.title, 128).fromAscii(entry.title);
    Steinberg::UString(info.shortTitle, 128).fromAscii(entry.short_title);
    Steinberg::UString(info.units, 128).fromAscii(entry.units);
    info.unitId = Steinberg::Vst::kRootUnitId;
    info.valueDesc.defaultValue = entry.default_value;
    info.valueDesc.minimum = 0.0;
    info.valueDesc.maximum = 1.0;
    info.valueDesc.stepCount = 0;  // continuous
    // No global parameter is associated with these note-expression types, so
    // use the SDK's "no parameter" sentinel rather than a literal 0 — a host
    // must not associate the type with real plug-in parameter id 0. The
    // kAssociatedParameterIDValid flag stays clear, so this field is advisory.
    info.associatedParameterId = Steinberg::Vst::kNoParamId;
    info.flags = entry.bipolar
                     ? NoteExpressionTypeInfo::kIsBipolar
                     : 0;
    return kResultTrue;
}

tresult PLUGIN_API PulpVst3Processor::getNoteExpressionStringByValue(
    int32 busIndex, int16 channel, NoteExpressionTypeID id,
    NoteExpressionValue valueNormalized /*in*/, String128 string /*out*/) {
    // Decline anything outside the surface the plug-in actually declares:
    // not MPE, wrong bus, a channel outside the event bus, or a type id that
    // is not one of the declared kNoteExprTypes.
    if (!mpe_.enabled || busIndex != 0) return kResultFalse;
    if (channel < 0 || channel >= detail::kVst3MidiChannels) return kResultFalse;
    if (!is_declared_note_expr_type(id)) return kResultFalse;

    // Tuning gets a semitone read-out; the remaining types fall back to the
    // normalized value. A minimal identity-style conversion is acceptable per
    // the interface contract — the value events drive the audio, not the string.
    char buf[128] = {0};
    if (id == kTuningTypeID) {
        std::snprintf(buf, sizeof(buf), "%.2f",
                      vst3_tuning_norm_to_semitones(valueNormalized));
    } else {
        std::snprintf(buf, sizeof(buf), "%.4f",
                      std::clamp(static_cast<double>(valueNormalized), 0.0, 1.0));
    }
    Steinberg::UString(string, 128).fromAscii(buf);
    return kResultTrue;
}

tresult PLUGIN_API PulpVst3Processor::getNoteExpressionValueByString(
    int32 busIndex, int16 channel, NoteExpressionTypeID id,
    const TChar* string /*in*/, NoteExpressionValue& valueNormalized /*out*/) {
    if (!mpe_.enabled || busIndex != 0 || string == nullptr) return kResultFalse;
    if (channel < 0 || channel >= detail::kVst3MidiChannels) return kResultFalse;
    if (!is_declared_note_expr_type(id)) return kResultFalse;

    // Parse the ASCII rendering of the string back to a normalized value, the
    // inverse of getNoteExpressionStringByValue.
    char ascii[128] = {0};
    Steinberg::UString(const_cast<TChar*>(string), 128).toAscii(ascii, sizeof(ascii));
    char* end = nullptr;
    const double parsed = std::strtod(ascii, &end);
    if (end == ascii) return kResultFalse;  // not a number

    if (id == kTuningTypeID) {
        // Inverse of plain = 240*(norm-0.5): norm = plain/240 + 0.5.
        valueNormalized = std::clamp(parsed / 240.0 + 0.5, 0.0, 1.0);
    } else {
        valueNormalized = std::clamp(parsed, 0.0, 1.0);
    }
    return kResultTrue;
}

// ── Parameter value <-> display string ──────────────────────────────────────
//
// VST3 hands these methods a NORMALIZED [0,1] value; the plugin author's
// ParamInfo::to_string / from_string work in PLAIN (min..max) units, so we
// denormalize/normalize through the parameter's ParamRange on the way in/out.
// When a parameter declares no converter, defer to SingleComponentEffect so
// the host's stock formatting is preserved (zero behavior change for existing
// plugins). The hidden MIDI-controller parameters have no ParamInfo, so they
// take the base path automatically.

tresult PLUGIN_API PulpVst3Processor::getParamStringByValue(
    ParamID tag, ParamValue valueNormalized, String128 string) {
    if (program_list_active_ && tag == detail::kVst3ProgramChangeParamId) {
        write_string128(string, programs_.name_at(detail::vst3_program_index_from_normalized(
                                    valueNormalized, programs_.size())));
        return kResultTrue;
    }
    const auto* info = store_.info(static_cast<state::ParamID>(tag));
    if (info) {
        const float plain =
            state::value_from_host_normalized(*info, static_cast<double>(valueNormalized));
        const std::string text = format_parameter_text(*info, plain);
        if (text.empty()) return kResultFalse;
        // fromAscii matches the rest of this adapter's String128 handling
        // (parameter titles/units are converted the same way). Typical display
        // units (dB, Hz, %, semitones) are ASCII.
        Steinberg::UString(string, 128).fromAscii(text.c_str());
        return kResultTrue;
    }
    return SingleComponentEffect::getParamStringByValue(tag, valueNormalized, string);
}

tresult PLUGIN_API PulpVst3Processor::getParamValueByString(
    ParamID tag, TChar* string, ParamValue& valueNormalized) {
    if (program_list_active_ && tag == detail::kVst3ProgramChangeParamId) {
        char ascii[256] = {0};
        if (string)
            Steinberg::UString(string, 128).toAscii(ascii, sizeof(ascii));
        for (std::size_t i = 0; i < programs_.size(); ++i) {
            if (programs_.name_at(i) == ascii) {
                valueNormalized = detail::vst3_normalized_from_program_index(i, programs_.size());
                return kResultTrue;
            }
        }
        return kResultFalse;
    }
    const auto* info = store_.info(static_cast<state::ParamID>(tag));
    if (info && string) {
        char ascii[256] = {0};
        Steinberg::UString(string, 128).toAscii(ascii, sizeof(ascii));
        if (const auto plain = parse_parameter_text(*info, ascii)) {
            valueNormalized = info->range.normalize(*plain);
            return kResultTrue;
        }
        return kResultFalse;
    }
    return SingleComponentEffect::getParamValueByString(tag, string, valueNormalized);
}

ParamValue PLUGIN_API PulpVst3Processor::normalizedParamToPlain(ParamID id,
                                                                ParamValue valueNormalized) {
    if (const auto* info = store_.info(static_cast<state::ParamID>(id)))
        return static_cast<ParamValue>(
            state::value_from_host_normalized(*info, static_cast<double>(valueNormalized)));
    return SingleComponentEffect::normalizedParamToPlain(id, valueNormalized);
}

ParamValue PLUGIN_API PulpVst3Processor::plainParamToNormalized(ParamID id, ParamValue plainValue) {
    if (const auto* info = store_.info(static_cast<state::ParamID>(id)))
        return static_cast<ParamValue>(
            state::host_normalized_from_value(*info, static_cast<float>(plainValue)));
    return SingleComponentEffect::plainParamToNormalized(id, plainValue);
}

// ── noteId -> (channel, note) linkage ──────────────────────────────────────

bool PulpVst3Processor::note_id_map_insert(int32 note_id, uint8_t channel,
                                           uint8_t note) {
    // A host that supplies no noteId (-1) is not a drop: there is simply
    // nothing to track, and a later expression with noteId -1 would not match
    // anyway. Report success so the caller does not count it as a failure.
    if (note_id < 0) return true;
    // Reuse an existing slot for the same noteId (a retrigger), else claim a
    // free slot. If the table is full the mapping is dropped (RT-safe); the
    // expression for that note simply won't route — never an allocation. The
    // caller bumps note_expression_drops_ on a false return.
    NoteIdSlot* free_slot = nullptr;
    for (auto& slot : note_id_map_) {
        if (slot.active && slot.note_id == note_id) {
            slot.channel = channel;
            slot.note = note;
            return true;
        }
        if (!slot.active && free_slot == nullptr) {
            free_slot = &slot;
        }
    }
    if (free_slot) {
        free_slot->active = true;
        free_slot->note_id = note_id;
        free_slot->channel = channel;
        free_slot->note = note;
        return true;
    }
    return false;  // table full — mapping dropped
}

void PulpVst3Processor::note_id_map_erase(int32 note_id) {
    if (note_id < 0) return;
    for (auto& slot : note_id_map_) {
        if (slot.active && slot.note_id == note_id) {
            slot.active = false;
            slot.note_id = -1;
            return;
        }
    }
}

const PulpVst3Processor::NoteIdSlot*
PulpVst3Processor::note_id_map_find(int32 note_id) const {
    if (note_id < 0) return nullptr;
    for (const auto& slot : note_id_map_) {
        if (slot.active && slot.note_id == note_id) return &slot;
    }
    return nullptr;
}

void PulpVst3Processor::note_id_map_clear() {
    for (auto& slot : note_id_map_) {
        slot.active = false;
        slot.note_id = -1;
    }
    // Reset the saturating drop counter at session boundaries (setup /
    // deactivate) so it reflects the current activation, not stale history.
    // Not reset per block — a host polls it to learn it exceeded capacity.
    note_expression_drops_.store(0, std::memory_order_relaxed);
}

tresult PLUGIN_API PulpVst3Processor::initialize(FUnknown* context) {
    PULP_TRACE_SCOPE_NAMED("lifecycle", "vst3_initialize");
    StartupTraceScope trace{"initialize"};
    trace.mark("before_base_initialize");
    auto result = SingleComponentEffect::initialize(context);
    trace.mark("after_base_initialize");
    if (result != kResultOk) return result;

    // An ARA-aware VST3 host (Cubase, Studio One) queries
    // IHostApplication from `context` and publishes its ARA factory under
    // the well-known key pulp::format::kVst3AraFactoryContextKey. Plugins
    // opt in to ARA by overriding Processor::create_ara_document_controller();
    // the adapter surfaces Pulp's companion factory through VST3 host
    // context negotiation.
    if (context) {
        FUnknownPtr<IHostApplication> host_app(context);
        if (host_app) {
            runtime::log_debug("VST3: IHostApplication present; publishing ARA factory "
                               "under kVst3AraFactoryContextKey='{}'",
                               pulp::format::kVst3AraFactoryContextKey);
            // Surface our factory. When non-null (PULP_HAS_ARA build) this
            // is what an ARA-aware host receives via its setHostContext
            // negotiation — the string key matches Celemony's convention.
            (void)pulp::format::ara_companion_factory_for(nullptr);
        }
    }

    owner_alive_.reset();

    // Create the Pulp processor
    trace.mark("before_factory");
    processor_ = factory_();
    trace.mark("after_factory");
    if (!processor_) return kInternalError;
    // Before any call into the processor: define_parameters() below may read it.
    processor_->set_runtime_context(make_runtime_context(WrapperFormat::vst3, Embedding::plugin,
                                                         host_application_name(context)));
    // Per-plug-in process setup (the GPU device layer's Dawn bootstrap) before any other
    // call into the processor can create GPU work.
    runtime::notify_plugin_instance_created(processor_->descriptor().bundle_id);
    panic_state_ = processor_->panic_state();
    panic_state_->attach(processor_->descriptor().produces_midi);
    sample_accurate_params_ = processor_->wants_sample_accurate_parameters();
    param_events_monitor_.arm(!sample_accurate_params_, &param_events_);

    // Resolve host accommodations once. Cross-host defenses such as
    // clamp_latency_to_nonneg apply regardless of the detected DAW;
    // host-specific quirks key off the detected host. The runtime policy
    // applies here via resolved_quirks().
    {
        const auto& host_info = processor_->runtime_context().host;
        quirks_ = resolved_quirks(host_info.type, host_info.version);
    }

    auto desc = processor_->descriptor();
    trace.mark("after_descriptor");
    // Capture before plug-in listeners can recursively normalize a write.
    // Registration order then preserves outer -> nested write order.
    processor_param_listener_ = store_.add_listener(
        [this](state::ParamID id, float value) {
            if (!ScopedProcessorParameterWrite::active() || ScopedHostParameterWrite::active())
                return;
            const auto index = boundary::find_param_index(store_.all_params(), id);
            if (index < processor_param_values_.size())
                processor_param_values_[index] = value;
        },
        state::ListenerThread::Audio);
    processor_->set_state_store(&store_);
    processor_->define_parameters(store_);
    trace.mark("after_define_parameters");
    request_editor_prewarm(*processor_);
    trace.mark("after_editor_prewarm");

    // Wire the MPE sidecar when the plug-in opts in. configure() binds the
    // tracker's callbacks once here on the host thread (never on the audio
    // thread); the buffer is reserved + capacity-limited in setupProcessing().
    // mpe_.enabled also gates the INoteExpressionController surface so a non-MPE
    // plug-in advertises nothing.
    mpe_.configure(desc.effective_capabilities().supports_mpe);
    if (mpe_.enabled) {
        runtime::log_info("VST3: MPE note-expression sidecar enabled for '{}'",
                          desc.name);
    }

    // If a host accommodation synthesizes a bypass parameter, inject it
    // before parameter registration so the loop below tags it kIsBypass
    // and caches bypass_param_id_. No-op when the accommodation is off.
    maybe_synthesize_bypass(store_, quirks_);

    // Publish the bundled factory presets as the root unit's program list.
    // The selection lives in the StateStore as a parameter, so it is saved with
    // the rest of the state and a restore brings it back: a host that replays
    // the stored selection after restoring a session then sees the current
    // program and changes nothing. The presets are read here, once, so a
    // program change on the audio thread never touches the file system.
    program_list_active_ = false;
    program_applied_.store(false, std::memory_order_relaxed);
    program_index_.store(0, std::memory_order_relaxed);
    programs_.build(store_, desc.manufacturer, desc.name, factory_presets_dir_);
    if (programs_.size() > 0) {
        if (store_.info(static_cast<state::ParamID>(detail::kVst3ProgramChangeParamId)) !=
            nullptr) {
            runtime::log_warn("VST3: ParamID {} is already a plugin parameter; "
                              "not publishing the factory program list",
                              detail::kVst3ProgramChangeParamId);
        } else {
            state::ParamInfo program{};
            program.id = detail::kVst3ProgramChangeParamId;
            program.name = "Program";
            program.range.min = 0.0f;
            program.range.max = static_cast<float>(std::max<std::size_t>(programs_.size() - 1, 1));
            program.range.default_value = 0.0f;
            program.range.step = 1.0f;
            store_.add_parameter(program);
            program_list_active_ = true;
        }
    }
    param_groups_ = std::make_unique<ParamGroupProjection>(store_.all_groups());
    selected_unit_ = kRootUnitId;

    // Report EDITOR parameter edits to the host, via the shared provenance
    // bridge (host_parameter_edit.hpp).
    //
    // Why this exists at all: the process() snapshot-diff below only catches
    // changes made DURING process() (the snapshot is taken at the top of the
    // block), so a value the editor wrote between two process calls is already
    // in the snapshot and is never reported. Without this, a knob drag moved
    // the DSP while the host's own parameter — and therefore automation write,
    // undo, and any generic UI — stayed frozen at the old value.
    //
    // Why the BRIDGE rather than the gesture-inference this replaces: an open
    // gesture is not evidence that the editor wrote the value. Host automation
    // arriving while the user holds a knob satisfied that test and was echoed
    // straight back at the host. The bridge decides on real provenance — the
    // writing thread plus the explicit ScopedHostParameterWrite scopes below —
    // and snapshots the normalized value ONCE per reported edit, so
    // performEdit and setParamNormalized can no longer disagree.
    edit_bridge_ = std::make_unique<HostParameterEditBridge>(
        store_, HostParameterEditBridge::Callbacks{
                    [this](state::ParamID id) { beginEdit(static_cast<ParamID>(id)); },
                    [this](state::ParamID id, float normalized, float plain) {
                        // The host may drop its last reference in performEdit.
                        const Steinberg::IPtr<FObject> self(static_cast<FObject*>(this));
                        // Report the edited value (the bridge's snapshot, never a
                        // re-read of the store) in double precision so the host
                        // writes back exactly what the editor set; a
                        // float-normalized 0 dB comes back 1.4e-6 dB off.
                        ParamValue host_value = static_cast<ParamValue>(normalized);
                        if (const auto* info = store_.info(id))
                            host_value = state::host_normalized_from_value(*info, plain);
                        performEdit(static_cast<ParamID>(id), host_value);
                        setParamNormalized(static_cast<ParamID>(id), host_value);
                    },
                    [this](state::ParamID id) { endEdit(static_cast<ParamID>(id)); }});

    // Add audio buses from descriptor (supports multi-bus: main, sidechain, aux).
    // PluginDescriptor carries channel counts rather than speaker positions, so
    // advertise a deterministic conventional VST3 topology for each common
    // width instead of collapsing every non-mono bus to stereo. An explicit
    // layout list is the exact contract, so its first entry is the initial
    // configuration (matching the other configurable format adapters).
    const auto* initial_layout = desc.supported_bus_layouts.empty()
        ? nullptr
        : &desc.supported_bus_layouts.front();
    if (initial_layout &&
        (initial_layout->inputs.size() != desc.input_buses.size() ||
         initial_layout->outputs.size() != desc.output_buses.size())) {
        runtime::log_info(
            "VST3: first supported_bus_layouts entry does not match descriptor bus counts");
        return kResultFalse;
    }
    Processor::BusesLayout initial_proposal;
    if (initial_layout) {
        initial_proposal.inputs = initial_layout->inputs;
        initial_proposal.outputs = initial_layout->outputs;
    } else {
        initial_proposal.inputs.reserve(desc.input_buses.size());
        initial_proposal.outputs.reserve(desc.output_buses.size());
        for (const auto& bus : desc.input_buses)
            initial_proposal.inputs.push_back(bus.default_channels);
        for (const auto& bus : desc.output_buses)
            initial_proposal.outputs.push_back(bus.default_channels);
    }
    if (!processor_->is_bus_layout_supported(initial_proposal)) {
        runtime::log_info(
            "VST3: initial descriptor bus layout is not supported by the Processor");
        return kResultFalse;
    }
    for (std::size_t i = 0; i < desc.input_buses.size(); ++i) {
        const auto& bus = desc.input_buses[i];
        const int channels = initial_layout
            ? initial_layout->inputs[i]
            : bus.default_channels;
        const auto arrangement =
            detail::vst3_canonical_speaker_arrangement(channels);
        if (!arrangement) {
            runtime::log_info(
                "VST3: cannot advertise input bus '{}' with unsupported {}-channel layout",
                bus.name, channels);
            return kResultFalse;
        }
        Steinberg::Vst::String128 busName;
        Steinberg::UString(busName, 128).fromAscii(bus.name.c_str());
        addAudioInput(busName,
            *arrangement,
            bus.optional ? Steinberg::Vst::BusTypes::kAux : Steinberg::Vst::BusTypes::kMain,
            bus.optional ? 0 : Steinberg::Vst::BusInfo::kDefaultActive);
    }
    for (std::size_t i = 0; i < desc.output_buses.size(); ++i) {
        const auto& bus = desc.output_buses[i];
        const int channels = initial_layout
            ? initial_layout->outputs[i]
            : bus.default_channels;
        const auto arrangement =
            detail::vst3_canonical_speaker_arrangement(channels);
        if (!arrangement) {
            runtime::log_info(
                "VST3: cannot advertise output bus '{}' with unsupported {}-channel layout",
                bus.name, channels);
            return kResultFalse;
        }
        Steinberg::Vst::String128 busName;
        Steinberg::UString(busName, 128).fromAscii(bus.name.c_str());
        addAudioOutput(busName,
            *arrangement,
            bus.optional ? Steinberg::Vst::BusTypes::kAux : Steinberg::Vst::BusTypes::kMain,
            bus.optional ? 0 : Steinberg::Vst::BusInfo::kDefaultActive);
    }

    // Add event buses for MIDI. The second argument is the advertised MIDI
    // channel count; hosts query controller mappings and outputs per channel.
    if (desc.accepts_midi) {
        addEventInput(STR16("MIDI In"), 16);
    }
    if (desc.produces_midi) {
        addEventOutput(STR16("MIDI Out"), 16);
    }

    // Register Pulp parameters with the VST3 parameter system
    for (const auto& param : store_.all_params()) {
        // Automation is opt-out: an ordinary parameter keeps the kCanAutomate
        // it has always carried, and only a parameter declared non-automatable
        // (or read-only, which the host must not write) withholds it.
        int32 flags = 0;
        if (state::is_automatable_param(param))
            flags |= ParameterInfo::kCanAutomate;
        if (state::is_hidden_param(param))
            flags |= ParameterInfo::kIsHidden;
        if (state::is_read_only_param(param))
            flags |= ParameterInfo::kIsReadOnly;

        int32 step_count = 0;
        if (state::is_discrete_param(param)) {
            const auto count = state::param_value_count(param);
            step_count = count > 0 ? static_cast<int32>(count - 1u) : 0;
        }

        // Tag the bypass param via the shared designation-first contract: a
        // declared `Bypass` designation wins, otherwise the legacy
        // boolean-"Bypass" name/range heuristic applies (see is_bypass_param).
        if (state::is_bypass_param(param)) {
            flags |= ParameterInfo::kIsBypass;
            // kIsBypass must advertise a toggle. A declared `Bypass`
            // designation is interpreted as off<0.5 / on>=0.5 regardless of its
            // ParamRange, and process() short-circuits on that same threshold,
            // so FORCE a 2-state step count here even when the range is
            // continuous. (The legacy heuristic only ever matches a boolean
            // range, so this is a no-op for it.) Hosts must see a bypass control
            // as a toggle, not a continuous knob.
            step_count = 1;
            // Remember which ParamID carries kIsBypass so process()
            // can short-circuit to pass-through audio without
            // invoking the Processor when the host sets it.
            bypass_param_id_ = param.id;
        }

        // The program selection is a program-change parameter, not a knob.
        if (program_list_active_ && param.id == detail::kVst3ProgramChangeParamId) {
            flags = ParameterInfo::kIsProgramChange |
                    (programs_.size() > 1 ? ParameterInfo::kIsList : 0);
            step_count = static_cast<int32>(programs_.size()) - 1;
        }

        // Build ParameterInfo with unit assignment
        Steinberg::Vst::ParameterInfo pinfo{};
        pinfo.id = static_cast<ParamID>(param.id);
        Steinberg::UString(pinfo.title, 128).fromAscii(param.name.c_str());
        Steinberg::UString(pinfo.units, 128).fromAscii(param.unit.c_str());
        pinfo.stepCount = step_count;
        pinfo.defaultNormalizedValue =
            state::host_normalized_from_value(param, param.range.default_value);
        pinfo.flags = flags;
        pinfo.unitId = param_groups_->find(param.group_id)
            ? static_cast<Steinberg::Vst::UnitID>(param.group_id)
            : Steinberg::Vst::kRootUnitId;

        parameters.addParameter(pinfo);
    }

    // Register hidden MIDI-controller parameters so the host accepts the
    // IMidiMapping assignments. VST3 requires every ParamID returned from
    // getMidiControllerAssignment to be a registered parameter; these are
    // flagged kIsHidden (NOT kCanAutomate) so they carry controller traffic
    // without cluttering the host's automation lanes. Only registered when
    // the plug-in accepts MIDI input, mirroring the event-bus gating — an
    // effect that ignores MIDI keeps its exact author-declared parameter
    // set, so existing parameter-count contracts are unaffected.
    //
    // Count: 16 channels × 130 controllers (128 CCs + channel aftertouch +
    // pitch bend) = 2080 hidden parameters, in the reserved ParamID range
    // [kVst3MidiCcParamBase, kVst3MidiCcParamEnd). The range is far above
    // any author-assigned ID; the per-ID collision guard below makes the
    // no-overlap guarantee hold even for a pathological high-ID plug-in.
    if (desc.accepts_midi) {
        midi_controller_mapping_active_ = true;
        // Membership bitmap: one bit per reserved controller slot. A slot is
        // set only when its ID was actually registered as a hidden controller
        // — i.e. it did not collide with a real plug-in parameter. This is the
        // single predicate used by getMidiControllerAssignment() and the
        // process()-side diversion below.
        registered_controller_ids_.assign(
            static_cast<std::size_t>(detail::kVst3MidiChannels *
                                     detail::kVst3ControllersPerChannel),
            false);
        for (int channel = 0; channel < detail::kVst3MidiChannels; ++channel) {
            for (int controller = 0;
                 controller < detail::kVst3ControllersPerChannel; ++controller) {
                const auto cc_id =
                    detail::vst3_midi_cc_param_id(channel, controller);
                // Never shadow a real plug-in parameter. The reserved range
                // cannot collide in practice, but if a plug-in ever picked an
                // ID inside it, the real parameter wins: we leave the bitmap
                // slot clear so this controller is neither registered, nor
                // reported by getMidiControllerAssignment, nor diverted from
                // store_ in process(). One consistent predicate, no corruption.
                if (store_.info(static_cast<state::ParamID>(cc_id)) != nullptr) {
                    runtime::log_info(
                        "VST3: MIDI controller ParamID {} collides with a "
                        "plugin parameter; skipping controller mapping for "
                        "channel {} controller {}",
                        cc_id, channel, controller);
                    continue;
                }
                Steinberg::Vst::ParameterInfo cinfo{};
                cinfo.id = cc_id;
                cinfo.stepCount = 0;
                cinfo.defaultNormalizedValue = 0.0;
                cinfo.flags = ParameterInfo::kIsHidden;
                cinfo.unitId = Steinberg::Vst::kRootUnitId;
                parameters.addParameter(cinfo);
                registered_controller_ids_[static_cast<std::size_t>(
                    cc_id - detail::kVst3MidiCcParamBase)] = true;
            }
        }
    }

    runtime::log_debug("VST3: initialized '{}' with {} parameters", desc.name,
                       store_.param_count());

    // Opt this plugin instance into the process-wide MainThreadDispatcher
    // backend. On macOS this installs or refcounts a Cocoa backend
    // posting to `dispatch_get_main_queue`, so host callbacks and view
    // code can post work to the DAW's main thread.
    main_thread_token_ = pulp::events::register_plugin_backend();

    // Liveness token shared with every main-thread lambda the restart path
    // posts, and the active flag that gates the paced poll loop. Created here
    // so a callback posted before terminate() but run after it sees a false
    // flag and skips touching this (now-destroyed) instance.
    drain_alive_ = std::make_shared<std::atomic<bool>>(true);
    poll_active_ = std::make_shared<std::atomic<bool>>(false);
    deferred_delivery_posted_ = std::make_shared<std::atomic<bool>>(false);

    state_keeper_.start();
    return kResultOk;
}

tresult PLUGIN_API PulpVst3Processor::terminate() {
    if (processor_)
        param_events_monitor_.report(*processor_);
    // Invalidate the liveness token FIRST so any main-thread lambda still
    // queued on the host run loop (a one-shot drain or a paced poll tick)
    // becomes a no-op and cannot dereference this instance after it is freed.
    // unregister_plugin_backend() additionally waits for in-flight backend
    // callbacks to drain, but the flag is the authoritative guard.
    if (poll_active_) poll_active_->store(false, std::memory_order_release);
    if (drain_alive_) drain_alive_->store(false, std::memory_order_release);
    owner_alive_.retire();
    // A host may still hold a contract view; its editor goes before the
    // processor that owns the editor factory.
    terminate_contract_views();

    // Symmetric teardown of the MainThreadDispatcher backend installed in
    // initialize().
    if (main_thread_token_ != 0) {
        pulp::events::unregister_plugin_backend(main_thread_token_);
        main_thread_token_ = 0;
    }
    processor_param_listener_ = {};
    processor_.reset();
    return SingleComponentEffect::terminate();
}

IPlugView* PLUGIN_API PulpVst3Processor::createView(FIDString name) {
    PULP_TRACE_SCOPE_NAMED("lifecycle", "vst3_create_view");
    StartupTraceScope trace{"createView"};
    trace.mark("entry");
    // VST3 hosts call createView("editor") to get the plugin's GUI
    if (name && strcmp(name, ViewType::kEditor) == 0) {
#ifdef PULP_VST3_GUI
        if (pulp::format::detail::editor_launch_blocked_by_environment()) {
            runtime::log_info("VST3 editor: disabled in headless/CI/test environment");
            return nullptr;
        }
        if (processor_)
            state_keeper_.window_probing(store_, *processor_);
        // A processor with an editor factory opens its editor through the
        // editor-host contract; create_view() stays the path without one.
        if (processor_) {
            if (auto* factory = processor_->editor_factory()) {
                trace.mark("before_contract_view");
                auto* view = ContractPlugView::create(*this, *processor_, store_, *factory,
                                                      [this](const HostActionRequest& request) {
                                                          return contract_host_action(request);
                                                      });
                if (view != nullptr) {
                    state_keeper_.window_opened();
                    contract_views_.push_back(view);
                } else {
                    state_keeper_.window_probe_cancel();
                }
                return view;
            }
        }
        if (processor_ && processor_->has_editor()) {
            trace.mark("before_make_plug_view");
            auto* view = make_plug_view(*processor_, store_, owner_alive_.capture(),
                                        remembered_editor_size_);
            if (view != nullptr)
                state_keeper_.window_opened();
            else
                state_keeper_.window_probe_cancel();
            return view;
        }
        state_keeper_.window_probe_cancel();
#endif
    }
    return nullptr;
}

tresult PLUGIN_API PulpVst3Processor::setBusArrangements(
    SpeakerArrangement* inputs, int32 numIns,
    SpeakerArrangement* outputs, int32 numOuts)
{
    // Any outcome below may rewrite bus arrangements; process() reads the SDK
    // buses directly until setActive()/setupProcessing() recaches them.
    bus_channel_cache_valid_.store(false, std::memory_order_relaxed);
    // VST3 hosts call this when the project's channel layout changes
    // (e.g. loading a stereo project over a mono plugin slot) and
    // expect the plug-in to either accept the request and apply it
    // to every bus or reject the whole proposal with kResultFalse.
    // Our prior impl just delegated to the parent, which left the
    // plug-in's view of `processor_->descriptor()` out of sync with
    // the actual VST3 bus channel counts.
    //
    // Strategy:
    //   * Reject if counts don't match what the descriptor declared.
    //   * Otherwise update every bus's ChannelCount in place and
    //     re-propagate to the base class. The descriptor's bus count
    //     is authoritative for bus identity; the *channel* count
    //     within each bus may shift mono↔stereo.
    if (!processor_) return kResultFalse;
    auto desc = processor_->descriptor();

    if (numIns != static_cast<int32>(desc.input_buses.size()) ||
        numOuts != static_cast<int32>(desc.output_buses.size())) {
        return kResultFalse;
    }

    // Processor::BusesLayout is count-only. Translate every common VST3
    // topology to its channel width, then let the Processor's explicit layout
    // set or override decide whether the complete proposal is supported.
    auto is_empty_mono_stereo = [](SpeakerArrangement a) {
        return a == SpeakerArr::kEmpty ||
               a == SpeakerArr::kMono ||
               a == SpeakerArr::kStereo;
    };

    bool all_empty_mono_stereo = true;
    for (int32 i = 0; i < numIns; ++i)
        if (!is_empty_mono_stereo(inputs[i])) all_empty_mono_stereo = false;
    for (int32 i = 0; i < numOuts; ++i)
        if (!is_empty_mono_stereo(outputs[i])) all_empty_mono_stereo = false;

    Processor::BusesLayout proposal;
    proposal.inputs.reserve(static_cast<std::size_t>(numIns));
    proposal.outputs.reserve(static_cast<std::size_t>(numOuts));
    bool all_common_layouts = true;
    for (int32 i = 0; i < numIns; ++i) {
        const auto channels = detail::vst3_common_channel_count(inputs[i]);
        if (!channels) {
            all_common_layouts = false;
            break;
        }
        proposal.inputs.push_back(*channels);
    }
    if (all_common_layouts) {
        for (int32 i = 0; i < numOuts; ++i) {
            const auto channels = detail::vst3_common_channel_count(outputs[i]);
            if (!channels) {
                all_common_layouts = false;
                break;
            }
            proposal.outputs.push_back(*channels);
        }
    }

    bool natively_supported = false;
    if (all_common_layouts) {
        natively_supported = processor_->is_bus_layout_supported(proposal);
    }
    // Apply channel counts to the AudioBus objects the parent registered
    // from descriptor() during initialize(). setArrangement is the VST3
    // SDK's canonical in-place mutator for a bus's channel layout.
    auto apply_arrangements = [&] {
        for (int32 i = 0; i < numIns; ++i)
            if (auto* bus = FCast<AudioBus>(audioInputs.at(i))) bus->setArrangement(inputs[i]);
        for (int32 i = 0; i < numOuts; ++i)
            if (auto* bus = FCast<AudioBus>(audioOutputs.at(i))) bus->setArrangement(outputs[i]);
    };

    const bool mono_effect_stereo_compat =
        numIns == 1 && numOuts == 1 && desc.input_buses.size() == 1 &&
        desc.output_buses.size() == 1 && desc.input_buses[0].default_channels == 1 &&
        desc.output_buses[0].default_channels == 1 && inputs[0] == SpeakerArr::kStereo &&
        outputs[0] == SpeakerArr::kStereo;

    if (!natively_supported) {
        // REAPER negotiates a stereo main bus for mono effects even when the
        // track is mono. Preserve the processor's strict mono prepare contract
        // while accepting that host shape through the existing silence
        // accommodation: process channel zero and clear the surplus channel.
        // When the arrangement is a mono/stereo layout the processor
        // explicitly vetoed, honor that veto. It encodes a real contract
        // such as linked main/sidechain channel counts or stereo-only
        // output, and there are no extra channels the silence
        // accommodation could neutralize.
        if (all_empty_mono_stereo && !mono_effect_stereo_compat) {
            runtime::log_info(
                "VST3 setBusArrangements: rejected processor-vetoed empty/mono/stereo "
                "layout ({} in / {} out buses) — honoring is_bus_layout_supported",
                numIns, numOuts);
            return kResultFalse;
        }

        if (mono_effect_stereo_compat) {
            apply_arrangements();
            silence_unsupported_active_ = true;
            runtime::log_info(
                "VST3 setBusArrangements: accepted stereo host shape for strict mono effect "
                "via channel-zero compatibility");
            return kResultTrue;
        }

        // An explicit layout list is an exact host-facing contract. Do not
        // widen it through the legacy unsupported-layout silence quirk: hosts
        // may cache an accepted arrangement and later instantiate the plugin
        // under a layout its descriptor never promised.
        if (!desc.supported_bus_layouts.empty()) {
            runtime::log_info(
                "VST3 setBusArrangements: rejected layout outside explicit "
                "supported_bus_layouts ({} in / {} out buses)",
                numIns, numOuts);
            return kResultFalse;
        }

        // The arrangement is not expressible as mono/stereo, such as 5.1,
        // but the host policy can request graceful silence instead of
        // rejection. process() clamps the processor's views to prepared
        // descriptor-default counts and zero-fills the host's surplus
        // channels so the processor never reads or writes past what
        // prepare() allocated.
        if (!quirks_.silence_unsupported_bus_arrangements) {
            runtime::log_info(
                "VST3 setBusArrangements: rejected unsupported layout "
                "({} in / {} out buses) — silence accommodation off",
                numIns, numOuts);
            return kResultFalse;
        }
        apply_arrangements();
        silence_unsupported_active_ = true;
        runtime::log_info(
            "VST3 setBusArrangements: accepted UNSUPPORTED layout via silence "
            "accommodation ({} in / {} out buses); extra channels silenced",
            numIns, numOuts);
        return kResultTrue;
    }

    // Some hosts report the stereo arrangement as natively supported even
    // though the Processor's declared contract is strict mono. Keep the
    // negotiated arrangement, but still clamp processing to channel zero.
    if (mono_effect_stereo_compat) {
        apply_arrangements();
        silence_unsupported_active_ = true;
        return kResultTrue;
    }

    silence_unsupported_active_ = false;
    apply_arrangements();
    runtime::log_debug("VST3 setBusArrangements: accepted {} in / {} out buses", numIns, numOuts);
    return kResultTrue;
}

tresult PLUGIN_API PulpVst3Processor::canProcessSampleSize(int32 symbolicSampleSize) {
    if (symbolicSampleSize == kSample32 || symbolicSampleSize == kSample64)
        return kResultTrue;
    return kResultFalse;
}

tresult PLUGIN_API PulpVst3Processor::setupProcessing(ProcessSetup& setup) {
    PULP_TRACE_SCOPE_NAMED("lifecycle", "vst3_setup_processing");
    StartupTraceScope trace{"setupProcessing"};
    trace.mark("entry");
    if (!processor_) return kInternalError;
    refresh_bus_channel_cache();

    // Native arrangements prepare the processor at the accepted main-bus
    // widths. The silence accommodation is deliberately different: it accepts
    // an unsupported host arrangement only to keep the host alive, so the DSP
    // must remain prepared at its descriptor-default safe width and process()
    // clamps/zeros the surplus channels.
    auto desc = processor_->descriptor();
    descriptor_main_mono_ =
        desc.default_input_channels() == 1 && desc.default_output_channels() == 1;
    int in_ch = desc.default_input_channels();
    int out_ch = desc.default_output_channels();
    if (!silence_unsupported_active_) {
        if (!desc.input_buses.empty()) {
            if (auto* bus = Steinberg::FCast<Steinberg::Vst::AudioBus>(
                    audioInputs.at(0))) {
                in_ch = static_cast<int>(Steinberg::Vst::SpeakerArr::getChannelCount(
                    bus->getArrangement()));
            }
        }
        if (!desc.output_buses.empty()) {
            if (auto* bus = Steinberg::FCast<Steinberg::Vst::AudioBus>(
                    audioOutputs.at(0))) {
                out_ch = static_cast<int>(Steinberg::Vst::SpeakerArr::getChannelCount(
                    bus->getArrangement()));
            }
        }
    }

    PrepareContext ctx;
    ctx.sample_rate = setup.sampleRate;
    ctx.max_buffer_size = setup.maxSamplesPerBlock;
    ctx.input_channels = in_ch;
    ctx.output_channels = out_ch;

    Processor::BusesLayout prepared_layout;
    prepared_layout.inputs.reserve(desc.input_buses.size());
    prepared_layout.outputs.reserve(desc.output_buses.size());
    for (std::size_t i = 0; i < desc.input_buses.size(); ++i) {
        int channels = desc.input_buses[i].default_channels;
        if (!silence_unsupported_active_) {
            if (auto* bus = Steinberg::FCast<Steinberg::Vst::AudioBus>(
                    audioInputs.at(static_cast<int32>(i)))) {
                channels = static_cast<int>(Steinberg::Vst::SpeakerArr::getChannelCount(
                    bus->getArrangement()));
            }
        }
        prepared_layout.inputs.push_back(channels);
    }
    for (std::size_t i = 0; i < desc.output_buses.size(); ++i) {
        int channels = desc.output_buses[i].default_channels;
        if (!silence_unsupported_active_) {
            if (auto* bus = Steinberg::FCast<Steinberg::Vst::AudioBus>(
                    audioOutputs.at(static_cast<int32>(i)))) {
                channels = static_cast<int>(Steinberg::Vst::SpeakerArr::getChannelCount(
                    bus->getArrangement()));
            }
        }
        prepared_layout.outputs.push_back(channels);
    }

    // A host may renegotiate a retained stereo shape after the adapter has
    // accepted it for channel-zero compatibility. Do not pass that shape into
    // a strict mono Processor::prepare(): ask the Processor's layout contract
    // and fall back to its descriptor-default width when the negotiated shape
    // is unsupported. process() performs the corresponding channel clamp.
    if (!processor_->is_bus_layout_supported(prepared_layout)) {
        in_ch = desc.default_input_channels();
        out_ch = desc.default_output_channels();
        prepared_layout.inputs.clear();
        prepared_layout.outputs.clear();
        for (const auto& bus : desc.input_buses)
            prepared_layout.inputs.push_back(bus.default_channels);
        for (const auto& bus : desc.output_buses)
            prepared_layout.outputs.push_back(bus.default_channels);
        ctx.input_channels = in_ch;
        ctx.output_channels = out_ch;
    }

    trace.mark("before_prepare");
    processor_->prepare(ctx);
    trace.mark("after_prepare");
    processor_->prepare_f64_fallback_scratch(ctx, prepared_layout);
    trace.mark("after_f64_scratch");
    prepared_context_ = ctx;
    prepared_layout_ = prepared_layout;
    has_prepared_context_ = true;
    native_f64_enabled_ = desc.effective_capabilities().supports_f64_audio;
    selected_sample_size_ = setup.symbolicSampleSize == kSample64 ? kSample64 : kSample32;

    // Cache what the processor's buffers are prepared for; the silence
    // accommodation clamps process() views to these counts, while native
    // negotiated layouts retain the accepted widths above.
    native_in_ = in_ch;
    native_out_ = out_ch;

    // Cache the prepared block size so process() can clamp an oversized
    // render down to it (defensive guard; well-behaved hosts never exceed
    // the advertised max).
    max_block_size_ = setup.maxSamplesPerBlock;

    // Pre-allocate buffer pointer arrays for real-time safety
    input_ptrs_.resize(ctx.input_channels);
    output_ptrs_.resize(ctx.output_channels);
    input64_ptrs_.resize(ctx.input_channels);
    output64_ptrs_.resize(ctx.output_channels);
    // The Processor API exposes only input bus 1 as its sidechain. Size every
    // pointer/conversion buffer from the accepted arrangement as well as the
    // declared default: setBusArrangements() may legitimately widen this bus,
    // and process() must neither allocate nor truncate it on the audio thread.
    int sidechain_storage = 0;
    if (desc.input_buses.size() > 1) {
        const int declared = desc.input_buses[1].default_channels;
        int accepted = declared;
        if (!silence_unsupported_active_) {
            auto* bus = Steinberg::FCast<Steinberg::Vst::AudioBus>(
                audioInputs.at(1));
            if (bus) {
                accepted = static_cast<int>(
                    Steinberg::Vst::SpeakerArr::getChannelCount(bus->getArrangement()));
            }
        }
        sidechain_storage = (std::max)(declared, accepted);
    }
    const std::size_t sidechain_capacity = sidechain_storage > 0
        ? static_cast<std::size_t>(sidechain_storage)
        : 0;
    sidechain_ptrs_.assign(sidechain_capacity, nullptr);
    sidechain64_ptrs_.assign(sidechain_capacity, nullptr);
    resize_sample_scratch(f64_input_scratch_, ctx.input_channels, ctx.max_buffer_size);
    resize_sample_scratch(f64_output_scratch_, ctx.output_channels, ctx.max_buffer_size);
    resize_sample_scratch(f64_sidechain_scratch_, sidechain_storage,
                          ctx.max_buffer_size);

    // Pre-size per-bus channel-pointer storage for the secondary (aux) output
    // buses the descriptor declares (everything past the main bus at index 0).
    // Each sub-vector is sized to the ACCEPTED VST3 bus arrangement — which
    // setBusArrangements() may have shifted mono↔stereo away from the descriptor
    // default — so the routing path in process() reuses this storage, never
    // allocates on the audio thread, and never drops a channel the host
    // negotiated. We size to max(accepted, declared) so a host that presents
    // the descriptor default after a wider negotiation still fits. Native
    // layouts report the accepted width as their process-view contract; the
    // unsupported-layout silence path retains the descriptor-safe width.
    const std::size_t declared_output_buses = desc.output_buses.size();
    const std::size_t aux_bus_count =
        declared_output_buses > 0 ? declared_output_buses - 1 : 0;
    aux_output_ptrs_.assign(aux_bus_count, {});
    aux_output64_ptrs_.assign(aux_bus_count, {});
    declared_aux_channels_.assign(aux_bus_count, 0);
    for (std::size_t b = 1; b < declared_output_buses; ++b) {
        const int declared = desc.output_buses[b].default_channels;
        int accepted = declared;
        if (auto* bus = Steinberg::FCast<Steinberg::Vst::AudioBus>(
                audioOutputs.at(static_cast<int32>(b)))) {
            accepted = static_cast<int>(
                Steinberg::Vst::SpeakerArr::getChannelCount(bus->getArrangement()));
        }
        declared_aux_channels_[b - 1] = silence_unsupported_active_
            ? declared
            : accepted;
        const int storage = (std::max)(declared, accepted);
        aux_output_ptrs_[b - 1].assign(
            storage > 0 ? static_cast<std::size_t>(storage) : 0, nullptr);
        aux_output64_ptrs_[b - 1].assign(
            storage > 0 ? static_cast<std::size_t>(storage) : 0, nullptr);
    }
    f64_aux_output_scratch_.assign(aux_bus_count, {});
    for (std::size_t b = 0; b < aux_bus_count; ++b) {
        f64_aux_output_scratch_[b].resize(aux_output_ptrs_[b].size());
        for (auto& channel : f64_aux_output_scratch_[b]) {
            channel.assign(
                ctx.max_buffer_size > 0 ? static_cast<std::size_t>(ctx.max_buffer_size) : 0u,
                0.0f);
        }
    }

    // Pre-allocate the per-block MIDI buffers and switch them to
    // realtime-capacity mode so add()/add_sysex_copy() in process() never grow
    // (and therefore never heap-allocate) on the audio thread. The worst-case
    // counts are generous for a single block; anything beyond is dropped
    // (RT-safe) rather than reallocated. 64 SysEx payloads × 512 bytes covers
    // typical MIDI-CI / device-inquiry traffic without a per-event allocation.
    constexpr std::size_t kMaxEventsPerBlock = 2048;
    constexpr std::size_t kMaxSysexPerBlock = 64;
    constexpr std::size_t kMaxSysexPayloadBytes = 512;
    midi_in_.reserve(kMaxEventsPerBlock, kMaxSysexPerBlock, kMaxSysexPayloadBytes);
    midi_out_.reserve(kMaxEventsPerBlock, kMaxSysexPerBlock, kMaxSysexPayloadBytes);
    midi_in_.set_realtime_capacity_limit(true);
    midi_out_.set_realtime_capacity_limit(true);

    // Reserve the MPE sidecar so process() never allocates: one inbound MIDI
    // event can fan out to several MPE callbacks (note-on + bend + pressure +
    // timbre), so size the buffer at the same worst-case event ceiling as the
    // MIDI buffers and pin it to realtime-capacity mode. Reset the noteId map
    // and tracker so a fresh activation starts with no stale per-note state.
    // Scratch for the parameter-event counting sort: one slot per event and
    // one count per sample offset in the largest block.
    param_sort_scratch_.resize(state::ParameterEventQueue::kCapacity);
    param_writes_.clear();
    processor_param_values_.reserve(store_.all_params().size());
    param_writes_.reserve(std::max<std::size_t>(store_.all_params().size(), 1));
    param_offset_counts_.resize(
        ctx.max_buffer_size > 0 ? static_cast<std::size_t>(ctx.max_buffer_size) : 1u);
    mpe_.reserve(kMaxEventsPerBlock);
    mpe_.reset();
    note_id_map_clear();

    // Size the per-channel dry-delay used by the bypass pass-through. The
    // host compensates the plugin path by getLatencySamples(), so the
    // bypassed dry copy must be delayed by exactly that many samples to stay
    // aligned with the host's plugin-delay-compensation. Allocate here, never
    // in process(); a 0 latency leaves the delay lines unused so the bypass
    // pass-through stays a zero-copy memcpy.
    bypass_.prepare(static_cast<int>(
        reported_latency_samples(processor_->latency_samples(), quirks_)));

    return SingleComponentEffect::setupProcessing(setup);
}

// Cadence of the paced main-thread restart poll. ~33ms (≈30 Hz) is well below
// any audible / PDC-relevant latency, far above a busy loop, and cheap: an
// idle tick is one relaxed atomic load and an early return.
namespace { constexpr int kRestartPollIntervalMs = 33; }

// Host callbacks (restartComponent / setDirty) are never delivered from inside
// a host-initiated call. process() only accumulates pending restart flags into
// restart_publisher_ (RT-safe), and a Processor only raises an atomic
// state-dirty flag. A host entrypoint that notices pending work requests a
// coalesced one-shot main-thread post; the post runs after the host call has
// returned, so the host no longer holds the lock it took around that call.
void PulpVst3Processor::schedule_host_notifications(InlineFallback fallback) {
    // Nothing pending — cheap early-out (two acquire atomic loads).
    if (!restart_publisher_.dispatch_armed() && !(processor_ && processor_->state_dirty_pending()))
        return;

    if (deferred_delivery_posted_ && drain_alive_) {
        // One queued post covers every pending edge; a later entrypoint in the
        // same burst has nothing to add.
        if (deferred_delivery_posted_->exchange(true, std::memory_order_acq_rel))
            return;
        // The lambda is lifetime-safe: it captures the shared alive flag and
        // only touches `this` while the flag is true (terminate() clears it
        // before the component is destroyed).
        auto alive = drain_alive_;
        auto posted = deferred_delivery_posted_;
        const bool accepted = pulp::events::MainThreadDispatcher::call_async([this, alive, posted] {
            posted->store(false, std::memory_order_release);
            if (alive->load(std::memory_order_acquire))
                deliver_pending_host_notifications();
        });
        if (accepted)
            return;
        deferred_delivery_posted_->store(false, std::memory_order_release);
    }

    // No main-thread dispatcher accepted the post (Windows / Linux hosts with
    // no registered backend). VST3 runs these entrypoints on the host's UI
    // thread, so a state-free query may still deliver inline to keep
    // notifications flowing; an activation transition never does — the flags
    // stay latched for the next query or poll tick.
    if (fallback == InlineFallback::allowed)
        deliver_pending_host_notifications();
}

void PulpVst3Processor::apply_program(std::size_t index, bool audio_thread, std::int32_t offset) {
    const auto values = programs_.values_at(index);
    program_index_.store(static_cast<std::int64_t>(index), std::memory_order_relaxed);
    program_applied_.store(true, std::memory_order_relaxed);
    const auto selection = static_cast<float>(index);

    if (audio_thread) {
        // Same writes the host's own automation makes for this block.
        queue_param_write(detail::kVst3ProgramChangeParamId, selection);
        for (const auto& setting : values) {
            queue_param_write(setting.id, setting.value);
            if (sample_accurate_params_)
                param_events_.push(state::ParameterEvent{setting.id, offset, setting.value});
        }
        parameter_objects_stale_.store(true, std::memory_order_release);
        restart_publisher_.note_pending(Steinberg::Vst::kParamValuesChanged);
        return;
    }

    {
        // A preset selection is the host's write, not an editor edit.
        const ScopedHostParameterWrite host_write;
        store_.set_value(detail::kVst3ProgramChangeParamId, selection);
        for (const auto& setting : values)
            store_.set_value(setting.id, setting.value);
    }
    // The base class keeps the host-visible parameter objects; refresh them so
    // a read-back right after the selection sees the preset.
    sync_parameter_objects_from_store();
    restart_publisher_.note_pending(Steinberg::Vst::kParamValuesChanged);
    schedule_host_notifications(InlineFallback::forbidden);
}

void PulpVst3Processor::sync_parameter_objects_from_store() {
    const ScopedHostParameterWrite host_write;
    for (const auto& param : store_.all_params()) {
        SingleComponentEffect::setParamNormalized(
            static_cast<ParamID>(param.id),
            state::host_normalized_from_value(param, store_.get_value(param.id)));
    }
}

bool PulpVst3Processor::program_change_needed(std::size_t index) const {
    // Until a program has been applied or restored, any selection counts. After
    // that, selecting the current program changes nothing: that is how a host
    // replaying the restored selection leaves the restored values alone.
    return !program_applied_.load(std::memory_order_relaxed) ||
           program_index_.load(std::memory_order_relaxed) != static_cast<std::int64_t>(index);
}

void PulpVst3Processor::deliver_pending_restart() {
    // A program the audio thread applied left the parameter objects behind the
    // store; bring them current before the host is told values changed.
    if (parameter_objects_stale_.exchange(false, std::memory_order_acq_rel))
        sync_parameter_objects_from_store();
    auto* handler = getComponentHandler();
    restart_publisher_.poll_main_thread([handler](int32 flags) {
        // restartComponent is a host callback: may lock / allocate / re-enter.
        // Safe here because this only runs at a main-thread safe point outside
        // any host-initiated call.
        if (handler) handler->restartComponent(flags);
    });
}

void PulpVst3Processor::deliver_pending_dirty() {
    if (!processor_)
        return;
    // Consume unconditionally: an edge that cannot be delivered (no handler, or
    // a host that predates IComponentHandler2) must not be left latched, or the
    // next drain would re-deliver a stale dirty long after the change.
    if (!processor_->consume_state_dirty_flag())
        return;
    state_keeper_.change_reported(true);
    // setDirty lives on IComponentHandler2, not IComponentHandler, so it has to
    // be queried off the handler the host gave us. Hosts that only implement the
    // v1 interface return null here and the edge is dropped.
    Steinberg::FUnknownPtr<Steinberg::Vst::IComponentHandler2> handler2(getComponentHandler());
    // A host callback: may lock / allocate / re-enter. Safe here because this
    // only runs at a main-thread safe point outside any host-initiated call.
    if (handler2)
        handler2->setDirty(true);
}

void PulpVst3Processor::deliver_pending_host_notifications() {
    // A host may call back into the plug-in from inside restartComponent (a
    // synchronous deactivate/reactivate on kReloadComponent, a latency
    // re-query on kLatencyChanged). Those nested entrypoints must not deliver
    // again.
    if (delivering_host_notifications_)
        return;
    delivering_host_notifications_ = true;
    deliver_pending_restart();
    deliver_pending_dirty();
    delivering_host_notifications_ = false;
}

void PulpVst3Processor::start_restart_poll() {
    if (!poll_active_) return;
    // Mark active and kick the first tick. Idempotent: re-marking active while
    // a tick chain is already running just keeps it running (the chain checks
    // poll_active_ before re-posting, so there is at most one live chain per
    // activation as long as start is only called from setActive(true)).
    poll_active_->store(true, std::memory_order_release);
    schedule_restart_poll_tick();
}

void PulpVst3Processor::schedule_restart_poll_tick() {
    // Capture the shared liveness + active flags by value so a tick that fires
    // after terminate()/deactivation is a safe no-op and never re-posts.
    auto alive = drain_alive_;
    auto active = poll_active_;
    pulp::events::MainThreadDispatcher::call_async_after(
        [this, alive, active] {
            if (!alive || !alive->load(std::memory_order_acquire)) return;
            if (!active || !active->load(std::memory_order_acquire)) return;
            deliver_pending_host_notifications();
            // Re-post only while still active. Stopping is cooperative: when
            // setActive(false)/terminate() clears `active`, the next tick
            // returns early above and the chain ends.
            if (active->load(std::memory_order_acquire))
                schedule_restart_poll_tick();
        },
        kRestartPollIntervalMs);
}

tresult PLUGIN_API PulpVst3Processor::setProcessing(TBool state) {
    // A processing restart breaks the host timeline the Processor last saw.
    if (state)
        timing_discontinuity_pending_.store(true, std::memory_order_release);
    return SingleComponentEffect::setProcessing(state);
}

tresult PLUGIN_API PulpVst3Processor::setActive(TBool state) {
    PULP_TRACE_SCOPE_NAMED("lifecycle", "vst3_set_active");
    StartupTraceScope trace{"setActive"};
    if (state)
        timing_discontinuity_pending_.store(true, std::memory_order_release);
    trace.mark(state ? "before_prepare" : "deactivate_entry");
    if (!state && processor_)
        param_events_monitor_.report(*processor_);
    if (state)
        refresh_bus_channel_cache();
    if (state && processor_ && has_prepared_context_) {
        processor_->prepare(prepared_context_);
        trace.mark("after_prepare");
        processor_->prepare_f64_fallback_scratch(prepared_context_, prepared_layout_);
        trace.mark("after_f64_scratch");
        // State restored after setup can select a different processing latency.
        // Refresh host bypass before warming either path at the new latency.
        const auto latency =
            static_cast<int>(reported_latency_samples(processor_->latency_samples(), quirks_));
        if (latency != bypass_.delay_samples())
            bypass_.prepare(latency);
    }
    if (!state && processor_) {
        processor_->release();
        // Drop any per-note expression state so a re-activation does not route
        // a stale noteId to a voice that no longer exists.
        mpe_.reset();
        note_id_map_clear();
    }
    // Hosts deactivate and reactivate while holding their processing lock, so
    // a restart the audio thread accumulated is never delivered from inside
    // this call. On activation it is posted for delivery once the host call
    // returns. On deactivation it stays latched: a restart delivered to a
    // component the host has just deactivated can make a host that services
    // it synchronously reactivate the component behind its own back, and the
    // host re-reads latency and tail when it activates again anyway.
    // Start/stop the paced poll so a mid-stream change while active is
    // delivered without an incidental host query.
    if (state && has_prepared_context_)
        warm_render_path();
    if (state)
        schedule_host_notifications(InlineFallback::forbidden);
    if (poll_active_) {
        if (state) {
            start_restart_poll();
        } else {
            poll_active_->store(false, std::memory_order_release);
        }
    }
    return SingleComponentEffect::setActive(state);
}

uint32 PLUGIN_API PulpVst3Processor::getLatencySamples() {
    // A host queries latency on the main thread, sometimes while holding its
    // processing lock (e.g. inside its own prepare). Schedule any pending
    // restart for delivery after this call rather than calling back into the
    // host from inside it. (Belt-and-suspenders alongside the paced poll.)
    schedule_host_notifications(InlineFallback::allowed);
    if (!processor_) return 0;
    // VST3 reports latency as unsigned, so a negative latency_samples()
    // would wrap to a huge value without the host-quirk clamp. When the
    // quirk is filtered out, the raw value passes through.
    return static_cast<uint32>(
        reported_latency_samples(processor_->latency_samples(), quirks_));
}

uint32 PLUGIN_API PulpVst3Processor::getTailSamples() {
    // Same rationale as getLatencySamples: a host re-queries the tail on the
    // main thread after a kReloadComponent restart.
    schedule_host_notifications(InlineFallback::allowed);
    if (!processor_) return 0;
    auto tail = processor_->descriptor().tail_samples;
    if (tail < 0) return Steinberg::Vst::kInfiniteTail;
    return static_cast<uint32>(tail);
}

void PulpVst3Processor::queue_param_write(state::ParamID id, float value) {
    // Capacity is one slot per parameter (setupProcessing()); a host that
    // repeats a parameter's queue past that is written through now. Without
    // the reservation (no setupProcessing() yet) each value is written alone
    // rather than growing the vector on the audio thread.
    if (param_writes_.capacity() == 0) {
        store_.set_value_rt(id, value);
        return;
    }
    if (param_writes_.size() == param_writes_.capacity()) {
        store_.set_values_rt(param_writes_);
        param_writes_.clear();
    }
    param_writes_.push_back({id, value});
}

void PulpVst3Processor::process_decode_input_parameters(ProcessData& data) {
    const ScopedHostParameterWrite host_write;
    param_events_.clear();
    // Each automated parameter's value is collected here and written to the
    // store as one batch after the queues are read.
    param_writes_.clear();

    // Reset the reused per-block MIDI buffers up front. They are cleared here
    // (not just before the event loop below) because MIDI controllers arrive
    // as parameter changes in the loop that follows and are decoded straight
    // into midi_in_; both the reserved short-event store and the SysEx sidecar
    // must be empty before either source appends. clear()/clear_sysex() recycle
    // reserved capacity, so this stays allocation-free.
    midi_in_.clear();
    midi_in_.clear_sysex();
    midi_out_.clear();
    midi_out_.clear_sysex();

    // Read parameter changes from host and sync to Pulp StateStore
    if (data.inputParameterChanges) {
        int32 count = data.inputParameterChanges->getParameterCount();
        for (int32 i = 0; i < count; ++i) {
            auto* queue = data.inputParameterChanges->getParameterData(i);
            if (queue) {
                ParamID id = queue->getParameterId();
                int32 point_count = queue->getPointCount();
                if (point_count > 0) {
                    // The program-change parameter selects a factory preset.
                    // The last point of the block wins; the preset's values
                    // are already in memory, so this stays off the file system.
                    if (program_list_active_ && id == detail::kVst3ProgramChangeParamId) {
                        ParamValue value;
                        int32 offset;
                        if (queue->getPoint(point_count - 1, offset, value) == kResultTrue) {
                            const auto index =
                                detail::vst3_program_index_from_normalized(value, programs_.size());
                            if (program_change_needed(index))
                                apply_program(index, true, offset);
                        }
                        continue;
                    }
                    // Parameter changes whose ID is a REGISTERED hidden
                    // controller are MIDI controllers the host routed through
                    // IMidiMapping, not real plug-in parameters. The predicate
                    // is is_registered_controller() (the same bitmap the
                    // registration and assignment paths use), NOT a bare range
                    // test: a real plug-in parameter that happens to fall in
                    // the reserved range was never registered as a controller,
                    // so it is NOT diverted here and still reaches store_.
                    // Decode each point into a sample-accurate MIDI message on
                    // the same midi_in_ buffer the note/SysEx path uses; these
                    // never touch store_ or param_events_.
                    if (is_registered_controller(static_cast<state::ParamID>(id))) {
                        const auto decoded = detail::vst3_decode_midi_cc_param(
                            static_cast<state::ParamID>(id));
                        const auto channel =
                            static_cast<uint8_t>(decoded.channel);
                        for (int32 point = 0; point < point_count; ++point) {
                            ParamValue value;
                            int32 offset;
                            if (queue->getPoint(point, offset, value) !=
                                kResultTrue) {
                                continue;
                            }
                            // Defensive value/offset hardening. Hosts normally
                            // send normalized 0..1 at a valid in-block offset,
                            // but the bridge must not emit a malformed MIDI byte
                            // or an out-of-block sample offset.
                            const double norm = std::clamp(
                                static_cast<double>(value), 0.0, 1.0);
                            // Outside the rendered frames: refused and
                            // counted, never clamped.
                            if (!event_admission_.admit(offset))
                                continue;
                            midi::MidiEvent me;
                            if (decoded.controller == detail::kVst3CtrlPitchBend) {
                                // Normalized 0..1 → 14-bit pitch bend
                                // (0..16383, center 8192).
                                const auto bend14 = static_cast<uint16_t>(
                                    std::clamp<int>(
                                        static_cast<int>(norm * 16383.0 + 0.5),
                                        0, 16383));
                                me = midi::MidiEvent::pitch_bend(channel, bend14);
                            } else if (decoded.controller ==
                                       detail::kVst3CtrlAfterTouch) {
                                // Channel pressure (status 0xD0): 7-bit value,
                                // no factory helper, so build the message
                                // directly.
                                const auto v7 = static_cast<uint8_t>(
                                    std::clamp<int>(
                                        static_cast<int>(norm * 127.0 + 0.5),
                                        0, 127));
                                me = midi::MidiEvent{
                                    choc::midi::ShortMessage(
                                        static_cast<uint8_t>(0xD0 | (channel & 0x0F)),
                                        v7, 0),
                                    0, 0.0};
                            } else {
                                // Standard CC 0..127.
                                const auto v7 = static_cast<uint8_t>(
                                    std::clamp<int>(
                                        static_cast<int>(norm * 127.0 + 0.5),
                                        0, 127));
                                me = midi::MidiEvent::cc(
                                    channel,
                                    static_cast<uint8_t>(decoded.controller),
                                    v7);
                            }
                            me.sample_offset = offset;
                            midi_in_.add(me);
                        }
                        continue;
                    }
                    // A processor that reads sample-accurate automation gets
                    // every point in the queue; any other gets only the
                    // block's last value. Either way the store, block-rate
                    // state, is written once: per point it cost a revisioned
                    // atomic write plus a listener notification each time.
                    const auto param_id = static_cast<state::ParamID>(id);
                    const auto* info = store_.info(param_id);
                    const auto plain = [info](ParamValue value) {
                        return info ? state::value_from_host_normalized(*info, value)
                                    : static_cast<float>(value);
                    };
                    if (!sample_accurate_params_) {
                        ParamValue value;
                        int32 offset;
                        if (point_count > 0 &&
                            queue->getPoint(point_count - 1, offset, value) == kResultTrue)
                            queue_param_write(param_id, plain(value));
                        continue;
                    }
                    bool any_point = false;
                    float last_value = 0.0f;
                    for (int32 point = 0; point < point_count; ++point) {
                        ParamValue value;
                        int32 offset;
                        if (queue->getPoint(point, offset, value) != kResultTrue) {
                            continue;
                        }
                        // VST3 hands normalized 0-1 values; the DSP cursor and
                        // the store both want the plain value. A continuous
                        // parameter keeps the host's exact value, as it does in
                        // the plain-value formats.
                        last_value = plain(value);
                        param_events_.push(state::ParameterEvent{
                            param_id, static_cast<int32_t>(offset), last_value});
                        any_point = true;
                    }
                    if (any_point)
                        queue_param_write(param_id, last_value);
                }
            }
        }
    }
    store_.set_values_rt(param_writes_);
    param_writes_.clear();
    if (sample_accurate_params_)
        param_events_.sort(param_sort_scratch_, param_offset_counts_);
}

void PulpVst3Processor::refresh_bus_channel_cache() {
    const auto fill = [](const BusList& buses, std::array<int, kCachedBusCount>& out) {
        const std::size_t count = std::min<std::size_t>(buses.size(), kCachedBusCount);
        for (std::size_t b = 0; b < count; ++b) {
            auto* bus = FCast<AudioBus>(buses.at(static_cast<int32>(b)));
            out[b] =
                bus ? static_cast<int>(SpeakerArr::getChannelCount(bus->getArrangement())) : -1;
        }
        return count;
    };
    cached_in_bus_count_ = fill(audioInputs, expected_in_channels_);
    cached_out_bus_count_ = fill(audioOutputs, expected_out_channels_);
    bus_channel_cache_valid_.store(true, std::memory_order_relaxed);
}

bool PulpVst3Processor::process_validate_layout(
    ProcessData& data, bool host_f64, int original_num_samples) {
    const bool descriptor_main_mono = descriptor_main_mono_;
    const auto zero_host_outputs = [&] {
        if (!data.outputs) return;
        for (int32 b = 0; b < data.numOutputs; ++b) {
            auto& bus = data.outputs[b];
            for (int32 ch = 0; ch < bus.numChannels; ++ch) {
                if (host_f64 && bus.channelBuffers64 && bus.channelBuffers64[ch]) {
                    boundary::zero_f64(
                        bus.channelBuffers64[ch],
                        static_cast<std::uint32_t>(original_num_samples));
                } else if (!host_f64 && bus.channelBuffers32 &&
                           bus.channelBuffers32[ch]) {
                    std::memset(bus.channelBuffers32[ch], 0,
                                sizeof(float) * original_num_samples);
                }
            }
            bus.silenceFlags = bus.numChannels >= 64
                ? ~Steinberg::uint64{0}
                : (bus.numChannels > 0
                       ? (Steinberg::uint64{1} << bus.numChannels) - 1
                       : 0);
        }
    };
    const auto host_bus_is_valid = [&](const AudioBusBuffers& host_bus, int expected_channels,
                                       bool allow_mono_stereo_compat, bool input_bus) {
        if (expected_channels < 0)
            return false;
        // A declared audio bus with zero host channels is not a usable
        // ProcessData layout.  Accept zero only for a genuinely channel-less
        // optional bus; otherwise reject before wiring zero-channel views into
        // the Processor (which otherwise renders silence while appearing
        // successful to the host).
        if (host_bus.numChannels == 0)
            return input_bus || expected_channels == 0;
        // REAPER may keep a stereo track bus around while routing a declared
        // mono plug-in through channel zero.  Treat that host shape as a
        // supported compatibility layout; process_wire_buffers clamps the
        // Processor view to its prepared mono arrangement and the surplus
        // host channel is explicitly cleared before publication.
        // A strict mono descriptor may be observed with either side of the
        // host's retained mono/stereo handoff.  Keep the descriptor contract
        // authoritative: only the single main bus may transition 1 <-> 2,
        // and the processor remains prepared at its descriptor-declared mono
        // width.  process_wire_buffers clears any surplus host output channel.
        const bool mono_width_transition =
            allow_mono_stereo_compat && descriptor_main_mono &&
            // setBusArrangements may have accepted REAPER's retained stereo
            // shape, making expected_channels appear to be 2 here. The
            // Processor descriptor remains the authority: its strict mono
            // view must still be clamped to channel zero.
            ((expected_channels == 1 && host_bus.numChannels == 2) ||
             (expected_channels == 2 && host_bus.numChannels == 1) ||
             (expected_channels == 2 && host_bus.numChannels == 2));
        if (host_bus.numChannels != expected_channels && !mono_width_transition)
            return false;
        // REAPER can retain the stereo ProcessData shape after negotiating a
        // mono arrangement.  Mark the same channel-zero accommodation used
        // by setBusArrangements() so the strict mono Processor never receives
        // the host's surplus channel during that transition.
        if (mono_width_transition)
            silence_unsupported_active_ = true;
        // Hosts may publish a silent input bus with no backing channel
        // pointers. Treat that as zero input so stateful processors continue
        // their tails; output storage remains mandatory. The wiring phase
        // substitutes adapter-owned zero buffers for these channels.
        if (host_f64) {
            if (!input_bus && !host_bus.channelBuffers64)
                return false;
            if (!input_bus && host_bus.channelBuffers64) {
                const int required =
                    allow_mono_stereo_compat && descriptor_main_mono ? 1 : host_bus.numChannels;
                for (int32 ch = 0; ch < required; ++ch)
                    if (!host_bus.channelBuffers64[ch])
                        return false;
            }
        } else {
            if (!input_bus && !host_bus.channelBuffers32)
                return false;
            if (!input_bus && host_bus.channelBuffers32) {
                const int required =
                    allow_mono_stereo_compat && descriptor_main_mono ? 1 : host_bus.numChannels;
                for (int32 ch = 0; ch < required; ++ch)
                    if (!host_bus.channelBuffers32[ch])
                        return false;
            }
        }
        return true;
    };

    bool malformed_layout =
        data.numInputs != static_cast<int32>(audioInputs.size()) ||
        data.numOutputs != static_cast<int32>(audioOutputs.size()) ||
        (data.numInputs > 0 && !data.inputs) ||
        (data.numOutputs > 0 && !data.outputs);
    // Expected widths come from the cache refreshed whenever the arrangement is
    // negotiated; a bus past the cache (or a stale cache) asks the SDK bus.
    const auto expected_width = [&](bool input, int32 b) -> int {
        const auto& cache = input ? expected_in_channels_ : expected_out_channels_;
        const std::size_t count = input ? cached_in_bus_count_ : cached_out_bus_count_;
        if (bus_channel_cache_valid_.load(std::memory_order_relaxed) &&
            static_cast<std::size_t>(b) < count)
            return cache[static_cast<std::size_t>(b)];
        auto* declared = FCast<AudioBus>((input ? audioInputs : audioOutputs).at(b));
        return declared ? static_cast<int>(SpeakerArr::getChannelCount(declared->getArrangement()))
                        : -1;
    };
    if (!malformed_layout) {
        for (int32 b = 0; b < data.numInputs; ++b) {
            if (!host_bus_is_valid(data.inputs[b], expected_width(true, b),
                                   b == 0 && data.numInputs == 1, true)) {
                malformed_layout = true;
                break;
            }
        }
    }
    if (!malformed_layout) {
        for (int32 b = 0; b < data.numOutputs; ++b) {
            if (!host_bus_is_valid(data.outputs[b], expected_width(false, b),
                                   b == 0 && data.numOutputs == 1, false)) {
                malformed_layout = true;
                break;
            }
        }
    }
    if (!malformed_layout) return true;

    zero_host_outputs();
    processor_->set_sidechain(nullptr);
    return false;
}

void PulpVst3Processor::process_wire_buffers(
    ProcessData& data, bool host_f64, bool native_f64, bool boundary_f64,
    int num_samples, int original_num_samples, int& in_channels,
    int& out_channels, int& sc_channels) {
    // Bus 0 routes to main input/output; bus 1 routes to
    // Processor::set_sidechain(). Additional input buses beyond index 1
    // are ignored because the Processor API exposes a single sidechain
    // slot.
    if (data.numInputs > 0) {
        in_channels = data.inputs[0].numChannels;
        if (in_channels == 0)
            in_channels = native_in_;
        if (host_f64) {
            in_channels = (std::min)(
                in_channels, static_cast<int>(f64_input_scratch_.size()));
        }
        input_ptrs_.resize(in_channels);
        input64_ptrs_.resize(in_channels);
        for (int ch = 0; ch < in_channels; ++ch) {
            if (native_f64) {
                input64_ptrs_[ch] = data.inputs[0].channelBuffers64
                    ? data.inputs[0].channelBuffers64[ch]
                    : nullptr;
                input_ptrs_[ch] = nullptr;
            } else if (boundary_f64) {
                auto* dst = f64_input_scratch_[static_cast<std::size_t>(ch)].data();
                const double* src =
                    data.inputs[0].numChannels > ch && data.inputs[0].channelBuffers64
                        ? data.inputs[0].channelBuffers64[ch]
                        : nullptr;
                input64_ptrs_[ch] = src;
                if (!src)
                    std::fill_n(dst, num_samples, 0.0f);
                boundary::copy_f64_to_f32(src, dst,
                                          static_cast<std::uint32_t>(num_samples));
                input_ptrs_[ch] = dst;
            } else {
                input64_ptrs_[ch] = nullptr;
                auto* src = data.inputs[0].numChannels > ch && data.inputs[0].channelBuffers32
                                ? data.inputs[0].channelBuffers32[ch]
                                : nullptr;
                if (src) {
                    input_ptrs_[ch] = src;
                } else {
                    // The f32 path does not clamp in_channels to the scratch
                    // width (only the f64 path above does), and the scratch is
                    // sized to the PREPARED input width — which is narrower
                    // than the host width whenever a strict mono Processor is
                    // accepted on a stereo host bus. Index it defensively and
                    // reuse channel zero's zeros for any surplus host channel:
                    // the Processor view is clamped to the prepared width, so a
                    // surplus channel is never read, but its pointer must still
                    // be in-bounds and non-null.
                    const auto idx = static_cast<std::size_t>(ch);
                    if (!f64_input_scratch_.empty()) {
                        auto& silent =
                            f64_input_scratch_[idx < f64_input_scratch_.size() ? idx : 0];
                        std::fill_n(silent.begin(), num_samples, 0.0f);
                        input_ptrs_[ch] = silent.data();
                    } else {
                        input_ptrs_[ch] = nullptr;
                    }
                }
            }
        }
    }
    // A VST3 bus can report numChannels > 0 while inactive — in that
    // state channelBuffers32 and its entries can be null. Publishing a
    // non-null sidechain then would hand processors null pointers they
    // would happily dereference. Require an active channel-buffer array
    // with a non-null first pointer before accepting the sidechain; fall
    // back to nullptr otherwise.
    if (data.numInputs > 1 &&
        data.inputs[1].numChannels > 0 &&
        ((host_f64 && data.inputs[1].channelBuffers64 &&
          data.inputs[1].channelBuffers64[0]) ||
         (!host_f64 && data.inputs[1].channelBuffers32 &&
          data.inputs[1].channelBuffers32[0]))) {
        sc_channels = data.inputs[1].numChannels;
        // setupProcessing() sizes this storage to the accepted native layout,
        // or to the descriptor default on the unsupported-layout silence path.
        // Clamp both sample formats so process() never grows a pointer vector on
        // the audio thread and accommodated layouts never reach unprepared DSP.
        sc_channels = (std::min)(
            sc_channels, static_cast<int>(sidechain_ptrs_.size()));
        sidechain_ptrs_.resize(sc_channels);
        sidechain64_ptrs_.resize(sc_channels);
        for (int ch = 0; ch < sc_channels; ++ch) {
            if (native_f64) {
                sidechain64_ptrs_[ch] = data.inputs[1].channelBuffers64
                    ? data.inputs[1].channelBuffers64[ch]
                    : nullptr;
                sidechain_ptrs_[ch] = nullptr;
            } else if (boundary_f64) {
                auto* dst = f64_sidechain_scratch_[static_cast<std::size_t>(ch)].data();
                const double* src = data.inputs[1].channelBuffers64
                    ? data.inputs[1].channelBuffers64[ch]
                    : nullptr;
                sidechain64_ptrs_[ch] = src;
                boundary::copy_f64_to_f32(src, dst,
                                          static_cast<std::uint32_t>(num_samples));
                sidechain_ptrs_[ch] = src ? dst : nullptr;
            } else {
                sidechain64_ptrs_[ch] = nullptr;
                sidechain_ptrs_[ch] = data.inputs[1].channelBuffers32[ch];
            }
        }
    }

    if (data.numOutputs > 0 && data.outputs[0].numChannels > 0) {
        out_channels = data.outputs[0].numChannels;
        if (host_f64) {
            out_channels = (std::min)(
                out_channels, static_cast<int>(f64_output_scratch_.size()));
        }
        output_ptrs_.resize(out_channels);
        output64_ptrs_.resize(out_channels);
        for (int ch = 0; ch < out_channels; ++ch) {
            if (native_f64) {
                output64_ptrs_[ch] = data.outputs[0].channelBuffers64 &&
                                     data.outputs[0].channelBuffers64[ch]
                    ? data.outputs[0].channelBuffers64[ch]
                    : nullptr;
                output_ptrs_[ch] = nullptr;
            } else if (boundary_f64) {
                output64_ptrs_[ch] = data.outputs[0].channelBuffers64 &&
                                     data.outputs[0].channelBuffers64[ch]
                    ? data.outputs[0].channelBuffers64[ch]
                    : nullptr;
                auto& scratch = f64_output_scratch_[static_cast<std::size_t>(ch)];
                // Zero only the frames this block renders: the boundary
                // writeback after process() copies exactly num_samples, so the
                // scratch tail past it is never read.
                std::fill_n(scratch.begin(), num_samples, 0.0f);
                output_ptrs_[ch] = data.outputs[0].channelBuffers64 &&
                                   data.outputs[0].channelBuffers64[ch]
                    ? scratch.data()
                    : nullptr;
            } else {
                output64_ptrs_[ch] = nullptr;
                output_ptrs_[ch] = data.outputs[0].channelBuffers32
                    ? data.outputs[0].channelBuffers32[ch]
                    : nullptr;
            }
        }
        // When the render was clamped above, the processor only writes the
        // first num_samples frames; zero the un-processable tail on every main
        // output channel so the host reads silence past the prepared max.
        if (original_num_samples > num_samples) {
            for (int ch = 0; ch < out_channels; ++ch) {
                if (host_f64) {
                    if (data.outputs[0].channelBuffers64 &&
                        data.outputs[0].channelBuffers64[ch]) {
                        boundary::zero_f64(
                            data.outputs[0].channelBuffers64[ch] + num_samples,
                            static_cast<std::uint32_t>(original_num_samples - num_samples));
                    }
                } else if (output_ptrs_[ch] != nullptr) {
                    std::memset(output_ptrs_[ch] + num_samples, 0,
                                sizeof(float) * (original_num_samples - num_samples));
                }
            }
        }
    }
    // Secondary (aux) output buses route to the Processor's richer
    // process(ProcessBuffers&) surface for multi-out instruments (drum
    // machines, multitimbral, stem renderers). Each routed aux bus is
    // pre-zeroed here first so a single-output Processor (the default
    // process(ProcessBuffers&) only writes the main output) leaves aux buses
    // silent rather than handing the host uninitialised memory, and a multi-out
    // Processor that writes only some aux channels still emits silence on the
    // channels it skipped. The aux views are assembled below from
    // aux_output_ptrs_ (pre-sized in setupProcessing()).
    for (int32 b = 1; b < data.numOutputs; ++b) {
        auto& bus = data.outputs[b];
        for (int32 ch = 0; ch < bus.numChannels; ++ch) {
            if (host_f64 && bus.channelBuffers64 && bus.channelBuffers64[ch]) {
                boundary::zero_f64(bus.channelBuffers64[ch],
                                   static_cast<std::uint32_t>(original_num_samples));
            } else if (!host_f64 && bus.channelBuffers32 && bus.channelBuffers32[ch]) {
                std::memset(bus.channelBuffers32[ch], 0,
                            sizeof(float) * original_num_samples);
            }
        }
    }
}

bool PulpVst3Processor::process_maybe_bypass(
    ProcessData& data, bool host_f64, int in_channels, int out_channels,
    int original_num_samples) {
    if (bypass_param_id_ != 0 &&
        store_.get_value(bypass_param_id_) >= 0.5f) {
        // All-or-nothing across the block: only delay when the boundary owns a
        // dry-delay line for every output channel. A channel count above the
        // shared boundary ceiling (kBoundaryMaxChannels) falls back to a
        // zero-delay copy for the whole block — degrading uniformly, never a
        // mix of delayed and undelayed channels.
        const bool delayed = bypass_.is_latency_compensated() &&
            out_channels <= static_cast<int>(bypass_.channel_capacity());
        for (int ch = 0; ch < out_channels; ++ch) {
            // A VST3 bus can report numChannels > 0 while individual
            // channelBuffers32[ch] entries are null; null-check before
            // writing. This guard mirrors the silence-accommodation path.
            if (host_f64) {
                auto* out64 = data.numOutputs > 0 && data.outputs[0].channelBuffers64
                    ? data.outputs[0].channelBuffers64[ch]
                    : nullptr;
                if (out64 == nullptr) continue;
                auto* in64 = data.numInputs > 0 &&
                                      ch < data.inputs[0].numChannels &&
                                      data.inputs[0].channelBuffers64
                    ? data.inputs[0].channelBuffers64[ch]
                    : nullptr;
                if (in64 != nullptr) {
                    if (delayed) {
                        for (int n = 0; n < original_num_samples; ++n) {
                            out64[n] = static_cast<double>(bypass_.process_sample(
                                static_cast<float>(in64[n]),
                                static_cast<std::size_t>(ch)));
                        }
                    } else {
                        std::memcpy(out64, in64,
                                    sizeof(double) * static_cast<std::size_t>(original_num_samples));
                    }
                } else {
                    boundary::zero_f64(out64,
                                       static_cast<std::uint32_t>(original_num_samples));
                }
                continue;
            }
            if (output_ptrs_[ch] == nullptr) continue;
            // Bypass is pure host-buffer passthrough (no processor scratch),
            // so it safely handles the full original block rather than the
            // clamped count. The dry-delay line is sized independently of the
            // block size (to the reported latency in setupProcessing()), so it
            // too processes the full `original_num_samples` — bypass stays a
            // true 1:1 host passthrough with no clamp tail to zero.
            if (ch < in_channels && input_ptrs_[ch] != nullptr) {
                if (delayed) {
                    // The plugin path is host-compensated by its reported
                    // latency, so the bypassed dry signal must be delayed by
                    // the same amount to stay sample-aligned with the host's
                    // plugin-delay-compensation. The delay line is fed only
                    // while bypassed: a one-time transient in the first
                    // reported-latency samples after engaging bypass is
                    // accepted (bypass toggling is a user action, not
                    // sample-critical) in exchange for a zero-cost
                    // non-bypassed path. Steady state emits input[n - latency].
                    const float* in = input_ptrs_[ch];
                    float* out = output_ptrs_[ch];
                    for (int n = 0; n < original_num_samples; ++n) {
                        out[n] = bypass_.process_sample(
                            in[n], static_cast<std::size_t>(ch));
                    }
                } else {
                    std::memcpy(output_ptrs_[ch], input_ptrs_[ch],
                                sizeof(float) * original_num_samples);
                }
            } else {
                std::memset(output_ptrs_[ch], 0,
                            sizeof(float) * original_num_samples);
            }
        }
        processor_->set_sidechain(nullptr);
        // Trigger reset is a single-exit invariant: a Reset/trigger param the
        // host raised this block must settle even though we short-circuited
        // before process(), or a panic/reset raised while bypassed would fire
        // late on the next non-bypassed block.
        if (!warming_render_path_)
            store_.reset_triggers_rt();
        return true;
    }
    return false;
}

void PulpVst3Processor::process_decode_input_events(ProcessData& data) {
    // midi_in_ / midi_out_ were reset at the top of process() (the controller
    // decode that runs in the parameter-change loop appends to midi_in_, so
    // the buffers cannot be cleared here). Note and SysEx events append on top
    // of any controllers already decoded for this block.
    if (data.inputEvents) {
        int32 event_count = data.inputEvents->getEventCount();
        for (int32 i = 0; i < event_count; ++i) {
            Event evt;
            if (data.inputEvents->getEvent(i, evt) == kResultOk) {
                // Every event decoded below carries a block offset. One
                // outside the rendered frames is refused and counted, never
                // clamped. Note expression is admitted only when it can be
                // routed (MPE on), and SysEx only when it carries a payload,
                // so an event that is ignored anyway is not counted.
                const bool timed_event =
                    evt.type == Event::kNoteOnEvent || evt.type == Event::kNoteOffEvent ||
                    evt.type == Event::kPolyPressureEvent ||
                    (evt.type == Event::kNoteExpressionValueEvent && mpe_.enabled) ||
                    (evt.type == Event::kDataEvent && evt.data.type == DataEvent::kMidiSysEx &&
                     evt.data.bytes && evt.data.size > 0);
                if (timed_event && !event_admission_.admit(evt.sampleOffset))
                    continue;
                if (evt.type == Event::kNoteOnEvent) {
                    const auto channel =
                        static_cast<uint8_t>(evt.noteOn.channel);
                    const auto note =
                        static_cast<uint8_t>(evt.noteOn.pitch);
                    auto me = midi::MidiEvent::note_on(
                        channel, note,
                        static_cast<uint8_t>(evt.noteOn.velocity * 127.0f));
                    me.sample_offset = evt.sampleOffset;
                    midi_in_.add(me);
                    // Remember this note's (channel, note) under its noteId so a
                    // later kNoteExpressionValueEvent referencing the same noteId
                    // routes to the right MPE voice. No-op when MPE is off or the
                    // host supplied no noteId (-1). A full table drops the
                    // mapping (RT-safe) and bumps the observable drop counter.
                    if (mpe_.enabled) {
                        if (!note_id_map_insert(evt.noteOn.noteId, channel,
                                                note)) {
                            note_expression_drops_.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                    }
                } else if (evt.type == Event::kNoteOffEvent) {
                    const auto channel =
                        static_cast<uint8_t>(evt.noteOff.channel);
                    auto me = midi::MidiEvent::note_off(
                        channel,
                        static_cast<uint8_t>(evt.noteOff.pitch),
                        static_cast<uint8_t>(evt.noteOff.velocity * 127.0f));
                    me.sample_offset = evt.sampleOffset;
                    midi_in_.add(me);
                    if (mpe_.enabled) {
                        note_id_map_erase(evt.noteOff.noteId);
                    }
                } else if (evt.type == Event::kPolyPressureEvent) {
                    // Poly (per-key) aftertouch. VST3 gives this its own event
                    // type rather than routing it through IMidiMapping, whose
                    // controller space only spans CC + channel aftertouch +
                    // pitch bend, so it is decoded here alongside the notes.
                    // Pressure arrives normalized; scale to the 7-bit MIDI 1.0
                    // value the Processor sees from every other adapter.
                    // Rounds rather than truncates so a host's exact 1.0 / 0.5
                    // land on 127 / 64 instead of drifting a step low.
                    const auto& pp = evt.polyPressure;
                    const float pressure = std::clamp(pp.pressure, 0.0f, 1.0f) * 127.0f + 0.5f;
                    auto me = midi::MidiEvent::poly_pressure(
                        static_cast<uint8_t>(pp.channel & 0x0F),
                        static_cast<uint8_t>(pp.pitch & 0x7F), static_cast<uint8_t>(pressure));
                    me.sample_offset = evt.sampleOffset;
                    midi_in_.add(me);
                } else if (evt.type == Event::kNoteExpressionValueEvent && mpe_.enabled) {
                    // Per-note expression. The event references the noteId of a
                    // live note-on; look up its (channel, note) and synthesize
                    // the channel-wide MIDI message the MpeVoiceTracker narrows
                    // back to the matching member-channel voice — the same
                    // sidecar contract the CLAP adapter uses
                    // (clap_adapter.cpp kNoteExpression path). Mapping:
                    //   kTuningTypeID     -> per-note pitch bend
                    //   kVolumeTypeID     -> per-note pressure (channel AT)
                    //   kBrightnessTypeID -> per-note timbre (CC74)
                    //
                    // SCOPING (by design, matches CLAP): VST3 note expression is
                    // noteId-targeted, but Pulp's per-note model IS MPE — one
                    // note per member channel — and the Processor has no
                    // noteId-targeted expression API. We therefore bridge to the
                    // MPE (channel-per-note) model via a channel-wide message.
                    // Routing is exact when each note lives on its own MPE member
                    // channel (the expressive-controller case MPE is built for);
                    // when multiple notes share one channel the expression
                    // collapses to channel-wide — identical to the CLAP path.
                    const auto& ne = evt.noteExpressionValue;
                    const NoteIdSlot* slot = note_id_map_find(ne.noteId);
                    if (slot == nullptr) {
                        // Expression for an unknown / already-released noteId
                        // (or one whose mapping was dropped on a full table).
                        // Nothing to route — count it as an observable drop.
                        note_expression_drops_.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                    if (slot != nullptr) {
                        const uint8_t channel = slot->channel;
                        const double norm =
                            std::clamp(ne.value, 0.0, 1.0);
                        midi::MidiEvent me{};
                        bool emitted = false;
                        if (ne.typeId == kTuningTypeID) {
                            // VST3 tuning is normalized over ±120 st; decode
                            // it to semitones here, then let the shared mapping
                            // normalize to the MPE member-bend default so the
                            // tracker expands it back to the right per-note
                            // bend (mirrors CLAP).
                            me = mpe::pitch_bend_from_semitones(
                                channel, vst3_tuning_norm_to_semitones(norm));
                            emitted = true;
                        } else if (ne.typeId == kVolumeTypeID) {
                            // Loudness axis -> channel pressure (status 0xD0).
                            me = mpe::channel_pressure(channel, norm);
                            emitted = true;
                        } else if (ne.typeId == kBrightnessTypeID) {
                            // Timbre -> CC 74.
                            me = mpe::timbre_cc(channel, norm);
                            emitted = true;
                        }
                        // kPanTypeID (and any other declared/unknown type) has
                        // no MPE axis, so it is accepted by the host but not
                        // routed into the sidecar.
                        if (emitted) {
                            me.sample_offset = evt.sampleOffset;
                            midi_in_.add(me);
                        }
                    }
                } else if (evt.type == Event::kDataEvent &&
                           evt.data.type == DataEvent::kMidiSysEx) {
                    // Route kData/kMidiSysEx payloads into MidiBuffer's
                    // variable-length sidecar. VST3 delivers the raw
                    // F0..F7 bytes in evt.data.bytes with length in
                    // evt.data.size.
                    if (evt.data.bytes && evt.data.size > 0) {
                        // Copy into the buffer's pooled payload storage rather
                        // than constructing a fresh std::vector per event — in
                        // realtime mode the copy reuses reserved capacity and
                        // does not allocate.
                        midi_in_.add_sysex_copy(
                            evt.data.bytes,
                            static_cast<std::size_t>(evt.data.size),
                            evt.sampleOffset,
                            0.0);
                    }
                }
            }
        }
    }

    // Controllers (decoded from parameter changes) and note/SysEx events are
    // appended from two independent sources, so the combined stream may not be
    // in sample order. Sort once so the Processor sees sample-accurate,
    // monotonically increasing offsets. std::sort over the reserved, bounded
    // events vector does not allocate.
    midi_in_.sort();
}

void PulpVst3Processor::process_publish_output_params(
    ProcessData& data, std::span<const state::ParamInfo> all_params) {
    // Nothing to publish unless the processor emitted explicit events or some
    // store write landed across process(); the snapshot diff below could only
    // find changes in the second case.
    if (output_param_events_.empty() && store_.state_generation() == pre_process_generation_)
        return;
    // The store moved, so the snapshot no longer matches the live values.
    snapshot_state_.valid = false;
    if (data.outputParameterChanges) {
        output_param_has_event_.assign(all_params.size(), 0);
        output_param_queue_cache_.assign(all_params.size(), nullptr);
        // (1) Sample-accurate explicit output events. Global-sort by offset so a
        // parameter's multiple points land in ascending order in its VST3 queue
        // (VST3 requires per-queue ascending sample offsets).
        output_param_events_.sort();
        const int32 last_frame = data.numSamples > 0 ? data.numSamples - 1 : 0;
        for (const auto& ev : output_param_events_) {
            const std::size_t idx =
                boundary::find_param_index(all_params, ev.param_id);
            if (idx == boundary::kParamIndexNotFound) continue;  // unknown — drop
            int32 offset = ev.sample_offset;
            if (offset < 0) offset = 0;
            if (offset > last_frame) offset = last_frame;  // clamp into the block
            auto*& queue = output_param_queue_cache_[idx];
            if (!queue) {
                int32 qi = 0;
                queue = data.outputParameterChanges->addParameterData(
                    static_cast<ParamID>(ev.param_id), qi);
            }
            if (queue) {
                int32 pt_index = 0;
                const ParamValue normalized =
                    state::host_normalized_from_value(all_params[idx], ev.value);
                queue->addPoint(offset, normalized, pt_index);
            }
            output_param_has_event_[idx] = 1;
        }
        // (2) Snapshot-diff fallback, skipping params already reported in (1).
        boundary::count_param_compares(all_params.size());
        for (std::size_t i = 0; i < all_params.size(); ++i) {
            if (output_param_has_event_[i]) {
                // Keep the VST3 parameter system synced to the final value even
                // though we reported the sample-accurate points above.
                SingleComponentEffect::setParamNormalized(
                    static_cast<ParamID>(all_params[i].id),
                    state::host_normalized_from_value(all_params[i],
                                                      store_.get_value(all_params[i].id)));
                continue;
            }
            const float current = processor_param_values_[i];
            if (boundary::changed_since_snapshot(current, param_snapshot_[i])) {
                int32 index = 0;
                auto* queue = data.outputParameterChanges->addParameterData(
                    static_cast<ParamID>(all_params[i].id), index);
                if (queue) {
                    int32 pt_index = 0;
                    queue->addPoint(0, state::host_normalized_from_value(all_params[i], current),
                                    pt_index);
                }
                // This is controller synchronization, not a new host write.
                // Never write the captured output back over a newer UI value.
                SingleComponentEffect::setParamNormalized(
                    static_cast<ParamID>(all_params[i].id),
                    state::host_normalized_from_value(all_params[i],
                                                      store_.get_value(all_params[i].id)));
            }
        }
    }
}

void PulpVst3Processor::process_publish_restart_flags() {
    {
        int32 flags = 0;
        if (processor_->consume_latency_changed_flag()) flags |= kLatencyChanged;
        if (processor_->consume_tail_changed_flag())    flags |= kReloadComponent;
        // note_pending() is the only thing the audio thread does here: an
        // atomic OR plus an exchange, no allocation and no lock. The matching
        // restartComponent(flags) host callback is delivered later on the main
        // thread, outside any host call: by the paced poll tick, or by a
        // one-shot post that the main-thread host entrypoints (setActive /
        // getLatencySamples / getTailSamples / getState) request. Calling
        // call_async here is deliberately avoided — it allocates and locks.
        restart_publisher_.note_pending(flags);
    }
}

tresult PLUGIN_API PulpVst3Processor::process(ProcessData& data) {
    if (!processor_) return kInternalError;
    bool host_f64 = data.symbolicSampleSize == kSample64 ||
                    (data.symbolicSampleSize != kSample32 && selected_sample_size_ == kSample64);
    // Some hosts (notably REAPER during a retained mono/stereo bus handoff)
    // keep symbolicSampleSize at kSample64 while exposing the actual audio
    // through channelBuffers32. The arrays themselves can remain non-null
    // while individual 64-bit channel entries are null after the first
    // callback, so selecting on the array pointer alone makes every later
    // block fail closed in process_validate_layout and appear as silence.
    // Select the ABI from complete per-channel storage; if neither ABI is
    // complete, retain the advertised choice so validation still fails closed.
    const auto bus_has_storage = [](const AudioBusBuffers& bus, bool f64) {
        if (bus.numChannels == 0)
            return true;
        if (f64) {
            if (!bus.channelBuffers64)
                return false;
            for (int32 ch = 0; ch < bus.numChannels; ++ch)
                if (!bus.channelBuffers64[ch])
                    return false;
        } else {
            if (!bus.channelBuffers32)
                return false;
            for (int32 ch = 0; ch < bus.numChannels; ++ch)
                if (!bus.channelBuffers32[ch])
                    return false;
        }
        return true;
    };
    if (host_f64) {
        bool f64_complete = true;
        bool f32_complete = true;
        // ProcessData may advertise buses while omitting the corresponding
        // array during a host-side bus handoff. Treat that shape as an
        // incomplete ABI and let process_validate_layout fail closed; do not
        // dereference a null bus array while selecting the sample format.
        if (data.inputs != nullptr && data.outputs != nullptr) {
            for (int32 b = 0; b < data.numInputs; ++b) {
                f64_complete = f64_complete && bus_has_storage(data.inputs[b], true);
                f32_complete = f32_complete && bus_has_storage(data.inputs[b], false);
            }
            for (int32 b = 0; b < data.numOutputs; ++b) {
                f64_complete = f64_complete && bus_has_storage(data.outputs[b], true);
                f32_complete = f32_complete && bus_has_storage(data.outputs[b], false);
            }
        } else {
            // Skip the per-bus probes; layout validation owns the deterministic
            // zero-output response for this malformed block.
            f64_complete = false;
            f32_complete = false;
        }
        // REAPER can advertise kSample64 while supplying the real stream in
        // complete f32 buffers.  A Processor without native f64 support must
        // consume that f32 stream; otherwise the advertised f64 arrays remain
        // zero and the adapter renders only the initial impulse callback.
        // Prefer the ABI explicitly selected by symbolicSampleSize whenever
        // its channel storage is complete. Some hosts expose non-null f32
        // aliases while actually rendering through the selected f64 buffers;
        // demoting solely because the Processor lacks native f64 would consume
        // those aliases and turn the host stream into silence. Fall back to
        // f32 only when the advertised f64 storage is incomplete.
        // A f32-only Processor must consume the complete f32 stream when a
        // host retains a stale/non-rendered f64 alias alongside it. REAPER's
        // mono handoff has exactly this shape: both channel arrays are
        // allocated, but only the f32 stream carries the rendered input.
        // Native f64 Processors continue to honor the negotiated f64 ABI.
        if (f32_complete && !f64_complete)
            host_f64 = false;
    }
    const bool native_f64 = host_f64 && native_f64_enabled_;
    const bool boundary_f64 = host_f64 && !native_f64;

    // Flush denormals to zero for the whole audio-callback body so quiet tails
    // in recursive filter/reverb/feedback state can't stall the host's audio
    // thread, then restore its prior FP mode on scope exit. See
    // docs/guides/dsp-threading.md "Numeric mode".
    pulp::signal::ScopedFlushDenormals flush_denormals;

    // Build buffer views
    int32 num_samples = data.numSamples;
    if (num_samples == 0) return kResultOk;

    // Max-block contract guard (defensive; well-behaved hosts never exceed the
    // advertised max). The Processor and all its scratch buffers were sized in
    // setupProcessing() to max_block_size_ (setup.maxSamplesPerBlock). A render
    // larger than that would overrun them and corrupt DSP state. Per the shared
    // max-block contract (max_block_contract.hpp) — matching CLAP/AU-v3/AAX —
    // clamp the processed region to the prepared max and zero the un-processable
    // tail [max_block_size_, original) on every main output channel so it reads
    // back as clean silence rather than garbage.
    const int32 original_num_samples = num_samples;
    num_samples = clamp_block_to_prepared_max(num_samples, max_block_size_);
    // Event times are admitted against the frames the Processor renders, so
    // an event in the unrendered tail of an oversized host block is refused.
    event_admission_ = pulp::format::EventTimeAdmission{num_samples};
    if (!process_validate_layout(data, host_f64, original_num_samples)) {
        if (!warming_render_path_)
            timing_block_skipped_ = true;
        return kResultOk;
    }

    // Phase (a): clear the reused param/MIDI buffers, decode host parameter
    // changes into the StateStore boundary, and divert IMidiMapping-registered
    // controller changes into midi_in_.
    process_decode_input_parameters(data);

    // Phase (d, f32 half): wire the host's main input, sidechain, and main
    // output channel pointers into the reused ptr vectors and pre-zero routed
    // aux output buses.
    int in_channels = 0;
    int out_channels = 0;
    int sc_channels = 0;
    process_wire_buffers(data, host_f64, native_f64, boundary_f64, num_samples,
                         original_num_samples, in_channels, out_channels,
                         sc_channels);

    // If the host accepted an arrangement the processor does not natively
    // support, the processor was prepare()'d for native_in_/native_out_
    // channels only. Hand the processor exactly those counts, and
    // zero-fill all host main-bus output channels first so channels the
    // processor does not write emit silence instead of uninitialised
    // memory.
    int proc_in = in_channels;
    int proc_out = out_channels;
    if (silence_unsupported_active_) {
        for (int ch = 0; ch < out_channels; ++ch) {
            if (host_f64 && output64_ptrs_[ch] != nullptr) {
                boundary::zero_f64(output64_ptrs_[ch],
                                   static_cast<std::uint32_t>(num_samples));
            } else if (!host_f64 && output_ptrs_[ch] != nullptr) {
                std::memset(output_ptrs_[ch], 0, sizeof(float) * num_samples);
            }
        }
        const int descriptor_in = native_in_;
        const int descriptor_out = native_out_;
        proc_in = (in_channels < descriptor_in) ? in_channels : descriptor_in;
        proc_out = (out_channels < descriptor_out) ? out_channels : descriptor_out;
    }
    audio::BufferView<const float> input_view(
        const_cast<const float* const*>(input_ptrs_.data()),
        proc_in, num_samples);
    audio::BufferView<float> output_view(
        output_ptrs_.data(), proc_out, num_samples);
    audio::BufferView<const float> sidechain_view(
        const_cast<const float* const*>(sidechain_ptrs_.data()),
        sc_channels, num_samples);
    std::array<ProcessBusBufferView<const float>, 2> input_buses{{
        {
            .info = {"Main In", 0, BusDirection::Input, BusRole::Main,
                     proc_in, false, data.numInputs > 0},
            .buffer = input_view,
        },
        {
            .info = {"Sidechain", 1, BusDirection::Input, BusRole::Sidechain,
                     sc_channels, true, sc_channels > 0},
            .buffer = sidechain_view,
        },
    }};
    // Build one ProcessBusBufferView per routed output bus. Index 0 is the
    // main output; each subsequent entry wires the host's aux output channel
    // pointers into aux_output_ptrs_ (pre-sized in setupProcessing()). Host
    // output buses beyond the declared/pre-sized set are zero-filled (above)
    // but not routed — the same safe fallback as before.
    static constexpr std::size_t kMaxOutputBuses = BusBufferSet::kMaxBuses;
    // A processor with no declared output (a MIDI effect) keeps an active main
    // output with no channels, or the default ProcessBuffers process() returns
    // without running it.
    const bool main_output_active = data.numOutputs > 0 || audioOutputs.empty();
    auto& output_buses = rt_output_buses_;
    output_buses[0] = {
        .info = {"Main Out", 0, BusDirection::Output, BusRole::Main, proc_out, false,
                 main_output_active},
        .buffer = output_view,
    };
    std::size_t routed_output_buses = 1;
    const std::size_t max_routed =
        (std::min)(static_cast<std::size_t>(data.numOutputs),
                   (std::min)(aux_output_ptrs_.size() + 1, kMaxOutputBuses));
    for (std::size_t b = 1; b < max_routed; ++b) {
        auto& bus = data.outputs[b];
        auto& ptrs = aux_output_ptrs_[b - 1];
        int aux_channels =
            (std::min)(static_cast<int>(bus.numChannels),
                       static_cast<int>(ptrs.size()));
        bool active = bus.channelBuffers32 != nullptr;
        if (host_f64) active = bus.channelBuffers64 != nullptr;
        if (active) {
            for (int ch = 0; ch < aux_channels; ++ch) {
                if (native_f64) {
                    auto& ptrs64 = aux_output64_ptrs_[b - 1];
                    ptrs64[static_cast<std::size_t>(ch)] =
                        bus.channelBuffers64 && bus.channelBuffers64[ch]
                            ? bus.channelBuffers64[ch]
                            : nullptr;
                    ptrs[static_cast<std::size_t>(ch)] = nullptr;
                } else if (boundary_f64) {
                    auto& ptrs64 = aux_output64_ptrs_[b - 1];
                    ptrs64[static_cast<std::size_t>(ch)] =
                        bus.channelBuffers64 && bus.channelBuffers64[ch]
                            ? bus.channelBuffers64[ch]
                            : nullptr;
                    auto& scratch =
                        f64_aux_output_scratch_[b - 1][static_cast<std::size_t>(ch)];
                    // Same bound as the main-output scratch above: the aux
                    // writeback copies exactly num_samples.
                    std::fill_n(scratch.begin(), num_samples, 0.0f);
                    ptrs[static_cast<std::size_t>(ch)] =
                        bus.channelBuffers64 && bus.channelBuffers64[ch]
                            ? scratch.data()
                            : nullptr;
                } else {
                    aux_output64_ptrs_[b - 1][static_cast<std::size_t>(ch)] = nullptr;
                    ptrs[static_cast<std::size_t>(ch)] = bus.channelBuffers32[ch];
                }
                const bool channel_valid = native_f64
                    ? aux_output64_ptrs_[b - 1][static_cast<std::size_t>(ch)] != nullptr
                    : ptrs[static_cast<std::size_t>(ch)] != nullptr;
                if (!channel_valid) {
                    // A null per-channel pointer demotes the whole bus to
                    // inactive so the Processor sees an empty bus rather than a
                    // half-valid BufferView.
                    active = false;
                    break;
                }
            }
        }
        if (!active) aux_channels = 0;
        // declared_channels reports the accepted native layout (or the
        // descriptor-safe width on the silence-accommodation path), captured in
        // setupProcessing. buffer.num_channels() carries the actual routed count
        // so matches_declared_layout() can still detect malformed host blocks.
        output_buses[routed_output_buses++] = {
            .info = {"Aux Out", b, BusDirection::Output, BusRole::Aux,
                     declared_aux_channels_[b - 1], true, active},
            .buffer = audio::BufferView<float>(ptrs.data(), aux_channels,
                                               num_samples),
        };
    }
    ProcessBuffers process_buffers{
        .inputs = ProcessBusBufferSet<const float>(input_buses),
        .outputs = ProcessBusBufferSet<float>(
            std::span(output_buses.data(), routed_output_buses)),
    };
    audio::BufferView<const double> input64_view(
        input64_ptrs_.data(), proc_in, num_samples);
    audio::BufferView<double> output64_view(
        output64_ptrs_.data(), proc_out, num_samples);
    audio::BufferView<const double> sidechain64_view(
        sidechain64_ptrs_.data(), sc_channels, num_samples);
    // The f64 bus views only feed process_f64(); fill them only for a block
    // that will run natively in f64.
    auto& input64_buses = rt_input64_buses_;
    auto& output64_buses = rt_output64_buses_;
    if (native_f64) {
        input64_buses[0] = {
            .info = {"Main In", 0, BusDirection::Input, BusRole::Main, proc_in, false,
                     data.numInputs > 0},
            .buffer = input64_view,
        };
        input64_buses[1] = {
            .info = {"Sidechain", 1, BusDirection::Input, BusRole::Sidechain, sc_channels, true,
                     sc_channels > 0},
            .buffer = sidechain64_view,
        };
        output64_buses[0] = {
            .info = {"Main Out", 0, BusDirection::Output, BusRole::Main, proc_out, false,
                     main_output_active},
            .buffer = output64_view,
        };
    }
    // The f64 aux views only feed process_f64(); the float and boundary paths
    // never read them.
    for (std::size_t b = 1; native_f64 && b < routed_output_buses; ++b) {
        if (b >= static_cast<std::size_t>(data.numOutputs)) break;
        auto& bus = data.outputs[b];
        auto& ptrs = aux_output64_ptrs_[b - 1];
        int aux_channels =
            (std::min)(static_cast<int>(bus.numChannels),
                       static_cast<int>(ptrs.size()));
        bool active = host_f64 && bus.channelBuffers64 != nullptr;
        if (active) {
            for (int ch = 0; ch < aux_channels; ++ch) {
                ptrs[static_cast<std::size_t>(ch)] =
                    bus.channelBuffers64[ch];
                if (!ptrs[static_cast<std::size_t>(ch)]) {
                    active = false;
                    break;
                }
            }
        }
        if (!active) aux_channels = 0;
        output64_buses[b] = {
            .info = {"Aux Out", b, BusDirection::Output, BusRole::Aux,
                     declared_aux_channels_[b - 1], true, active},
            .buffer = audio::BufferView<double>(ptrs.data(), aux_channels,
                                                num_samples),
        };
    }
    ProcessBuffers64 process_buffers64{
        .inputs = ProcessBusBufferSet<const double>(input64_buses),
        .outputs = ProcessBusBufferSet<double>(
            std::span(output64_buses.data(), routed_output_buses)),
    };

    // Phase (c): VST3 processBlockBypassed short-circuit. When the bypass
    // parameter is engaged the adapter does the pass-through itself and returns
    // before process(), releasing any MIDI state the processor left held.
    if (process_maybe_bypass(data, host_f64, in_channels, out_channels,
                             original_num_samples)) {
        if (!warming_render_path_) {
            timing_block_skipped_ = true;
            // The processor cannot end what it left sounding while it is bypassed.
            if (panic_state_) {
                panic_state_->release_held(midi_out_);
                write_midi_output(data, midi_out_);
            }
        }
        return kResultOk;
    }

    // Phase (b): decode host input events (notes, per-note expression, SysEx)
    // onto midi_in_ and sort the combined controller+note stream.
    process_decode_input_events(data);

    auto ctx = build_process_context(data, processSetup, num_samples, playhead_prev_,
                                     timing_discontinuity_pending_.load(std::memory_order_acquire),
                                     timing_block_skipped_);
    ctx.timing.refused_events = event_admission_.refused;
    // A reset owed by an earlier block's refused event reaches the Processor
    // in this block; this block's own refusals are owed to the next one. The
    // flag survives a block the Processor does not observe.
    const bool refusal_reset = refused_event_reset_pending_;
    refused_event_reset_pending_ = refusal_reset || event_admission_.refused != 0;

    // Prove no state restore is installing underneath this block. setState may
    // arrive on the main thread while the host keeps calling process() —
    // host-quirk row R6 records a DAW that does exactly that — and
    // Processor::deserialize_plugin_state() is documented as running with the
    // audio thread stopped. On contention pass the input through rather than
    // read plugin state a restore is halfway through rewriting.
    auto render_lock = state_restore_gate_.lock_for_render();
    if (render_lock)
        state_keeper_.rendering();
    if (!render_lock) {
        if (native_f64) {
            passthrough_block(output64_view, input64_view);
        } else {
            passthrough_block(output_view, input_view);
        }
        for (int32 b = 0; b < data.numOutputs; ++b) {
            data.outputs[b].silenceFlags = 0;
        }
        if (!warming_render_path_)
            timing_block_skipped_ = true;
        return kResultOk;
    }

    // Snapshot parameter values before processing so we can detect
    // plugin-side changes and report them to the host for automation recording
    auto all_params = store_.all_params();
    // Refresh the pre-process snapshot only when some store write landed since
    // it was taken. A refresh that overlapped a concurrent writer is not
    // trusted, so the next block takes it again.
    pre_process_generation_ = store_.state_generation();
    boundary::refresh_param_snapshot(store_, all_params, param_snapshot_, snapshot_state_,
                                     pre_process_generation_);
    processor_param_values_.assign(param_snapshot_.begin(), param_snapshot_.end());
    // Covers f32/f64 processor writes. Host writes carry their own scope and
    // are excluded by the inline capture listener.
    const ScopedProcessorParameterWrite processor_write;
    processor_->set_param_events(&param_events_);
    output_param_events_.clear();
    processor_->set_output_param_events(&output_param_events_);

    // MPE sidecar: run the (sorted) inbound MIDI — note on/off plus the
    // channel-wide messages synthesized from kNoteExpressionValueEvent above —
    // through the voice tracker, then hand the resulting per-note expression
    // buffer to the processor for the duration of this process() call. Events
    // stay sample-ordered because midi_in_ was just sorted. Mirrors the CLAP
    // adapter's set_mpe_input contract; clears per block, allocation-free.
    if (refusal_reset && !warming_render_path_) {
        mpe_.reset();
        ctx.reset_requested = true;
    }
    const bool mpe_ok = mpe_.run(*processor_, midi_in_);
    if (!mpe_ok) {
        midi_in_.clear();
        midi_in_.clear_sysex();
        note_id_map_clear();
        ctx.reset_requested = true;
    }

    // Wrap the plugin call in a ScopedNoAlloc so debug hooks can flag a
    // plugin that allocates on the audio thread.
    // A strict mono Processor accepted through REAPER's stereo compatibility
    // shape can still be rendered by a host that selected f64 buffers. Route
    // that one case through the Processor's prepared f64 fallback so its
    // channel-zero view stays direct, rather than relying on the adapter's
    // widened host scratch/writeback path. Native f64 processors and ordinary
    // negotiated layouts retain their existing paths.
    {
        pulp::runtime::ScopedNoAlloc no_alloc_guard;
        if (!warming_render_path_ && panic_state_)
            service_panic(*processor_, *panic_state_, midi_out_);
        if (warming_render_path_) {
            // Warm-up block: the Processor never runs, so nothing it owns moves.
        } else if (native_f64) {
            processor_->process_f64(process_buffers64, midi_in_, midi_out_, ctx);
        } else {
            processor_->process(process_buffers, midi_in_, midi_out_, ctx);
        }
        if (!warming_render_path_ && panic_state_)
            panic_state_->observe_midi_out(midi_out_);
    }
    if (!warming_render_path_) {
        // The Processor observed this block's timing facts. A host block
        // longer than the prepared maximum rendered only its prefix; the tail
        // is a skip the next block must acknowledge.
        timing_discontinuity_pending_.store(false, std::memory_order_release);
        timing_block_skipped_ = num_samples < original_num_samples;
        refused_event_reset_pending_ = event_admission_.refused != 0;
    }
    // VST3 puts the obligation to declare output silence on the plugin, and a
    // host is free to propagate its input silenceFlags into the output buffers
    // it hands us. A Processor may synthesize output from silence — a
    // generator, an oscillator, a DC/control-voltage source, a reverb tail — so
    // any bus we just rendered into must be reported as carrying signal.
    // Leaving a stale flag set hands the host a full buffer labeled silent.
    // The bypass path returns before this point and leaves the flags alone:
    // there the plugin is a wire, so upstream silence stays silence.
    for (int32 b = 0; b < data.numOutputs; ++b) {
        data.outputs[b].silenceFlags = 0;
    }

    if (boundary_f64) {
        if (data.numOutputs > 0 && data.outputs[0].channelBuffers64) {
            for (int ch = 0; ch < out_channels; ++ch) {
                if (data.outputs[0].channelBuffers64[ch]) {
                    boundary::copy_f32_to_f64(output_ptrs_[ch],
                                              data.outputs[0].channelBuffers64[ch],
                                              static_cast<std::uint32_t>(num_samples));
                }
            }
        }
        for (std::size_t b = 1; b < routed_output_buses; ++b) {
            if (b >= static_cast<std::size_t>(data.numOutputs)) break;
            auto& bus = data.outputs[b];
            if (!bus.channelBuffers64) continue;
            auto& ptrs = aux_output_ptrs_[b - 1];
            // Bounded by the routed view, not the host channel count: only the
            // view's channels have scratch wired (and zeroed) this block. A bus
            // demoted by a null mid-bus channel pointer has a zero-channel view,
            // so its stale scratch pointers are never dereferenced and the host
            // keeps the direct channelBuffers64 pre-zero from block start.
            const int aux_channels =
                static_cast<int>(output_buses[b].buffer.num_channels());
            for (int ch = 0; ch < aux_channels; ++ch) {
                boundary::copy_f32_to_f64(ptrs[static_cast<std::size_t>(ch)],
                                          bus.channelBuffers64[ch],
                                          static_cast<std::uint32_t>(num_samples));
            }
        }
    }
    if (warming_render_path_)
        return kResultOk;

    // Return trigger / momentary params (panic, reset, tap) to their default
    // now that the Processor has observed this block. Done before the
    // output-change scan below so the host records the auto-reset as automation.
    store_.reset_triggers_rt(processor_param_values_);

    // Phase (f): publish output parameter changes so the host can record
    // automation the plugin made during process().
    process_publish_output_params(data, all_params);

    // Phase (h): publish the processor's pending latency/tail restart flags.
    process_publish_restart_flags();

    write_midi_output(data, midi_out_);

    return kResultOk;
}

void PulpVst3Processor::warm_render_path() {
    if (!processor_ || max_block_size_ <= 0 || processSetup.symbolicSampleSize != kSample32)
        return;
    const int frames = std::min(max_block_size_, 64);
    std::vector<std::vector<float>> storage;
    std::vector<std::vector<float*>> pointers;
    // Reserved up front so the pointers handed to the host buffers stay valid.
    storage.reserve(64);
    pointers.reserve(64);
    auto make_buses = [&](BusList& buses, std::vector<AudioBusBuffers>& out) {
        out.assign(buses.size(), AudioBusBuffers{});
        for (std::size_t b = 0; b < buses.size(); ++b) {
            auto* bus = FCast<AudioBus>(buses.at(static_cast<int32>(b)));
            int channels =
                bus ? static_cast<int>(SpeakerArr::getChannelCount(bus->getArrangement())) : 0;
            if (storage.size() + static_cast<std::size_t>(channels) > storage.capacity() ||
                pointers.size() == pointers.capacity())
                channels = 0;
            auto& ptrs = pointers.emplace_back();
            for (int ch = 0; ch < channels; ++ch)
                ptrs.push_back(storage.emplace_back(static_cast<std::size_t>(frames), 0.0f).data());
            out[b].numChannels = channels;
            out[b].channelBuffers32 = channels > 0 ? ptrs.data() : nullptr;
        }
    };
    std::vector<AudioBusBuffers> inputs, outputs;
    make_buses(audioInputs, inputs);
    make_buses(audioOutputs, outputs);
    ProcessData data{};
    data.processMode = processSetup.processMode;
    data.symbolicSampleSize = kSample32;
    data.numSamples = frames;
    data.numInputs = static_cast<int32>(inputs.size());
    data.numOutputs = static_cast<int32>(outputs.size());
    data.inputs = inputs.empty() ? nullptr : inputs.data();
    data.outputs = outputs.empty() ? nullptr : outputs.data();
    const auto playhead = playhead_prev_;
    warming_render_path_ = true;
    process(data);
    warming_render_path_ = false;
    // The warm-up is not a block the Processor saw: the first host block must
    // still diff its transport against "no previous block".
    playhead_prev_ = playhead;
}

tresult PLUGIN_API PulpVst3Processor::setParamNormalized(ParamID id, ParamValue value) {
    const auto result = SingleComponentEffect::setParamNormalized(id, value);
    if (result != kResultOk)
        return result;
    // The program-change parameter is not a plug-in parameter: it selects a
    // factory preset, which then writes the parameters that preset names.
    if (program_list_active_ && id == detail::kVst3ProgramChangeParamId) {
        const auto index = detail::vst3_program_index_from_normalized(value, programs_.size());
        // A host that replays the current selection must not reapply the preset
        // over values the user has since changed.
        if (program_change_needed(index))
            apply_program(index, false, 0);
        return result;
    }
    // Mirror the accepted value into the StateStore on the calling (main)
    // thread. process_decode_input_parameters() still applies the host's
    // parameter queue during process(); this only guarantees that a write the
    // host has already acknowledged is observable to getState() before any
    // audio block runs. Registered hidden controllers are MIDI mappings rather
    // than plug-in parameters and must not be written into the store.
    if (!is_registered_controller(static_cast<state::ParamID>(id))) {
        // The same guard setState() uses: a host-originated write must not be
        // echoed back at the host as editor automation.
        const ScopedHostParameterWrite host_write;
        const auto param_id = static_cast<state::ParamID>(id);
        // An echo of the store's own value (the editor reporting an edit) maps
        // back to it exactly; skip the write rather than replace it with the
        // double round trip, which can differ from it in the last bit.
        if (const auto* info = store_.info(param_id);
            info && state::host_normalized_from_value(*info, store_.get_value(param_id)) != value)
            store_.set_value(param_id,
                             state::value_from_host_normalized(*info, static_cast<double>(value)));
    }
    return result;
}

tresult PLUGIN_API PulpVst3Processor::getState(IBStream* stream) {
    // getState runs on the main thread — another opportunity to schedule a
    // pending restart (alongside the paced poll and the latency/tail queries).
    schedule_host_notifications(InlineFallback::allowed);
    if (!processor_) return kResultFalse;
    auto data = state_keeper_.save(store_, *processor_,
                                   plugin_state_io::StoreLayout::processor_owned_when_declared);
    if (data.empty())
        return kResultFalse; // too large to write; the host keeps what it has
    constexpr std::size_t kMostPerWrite = std::size_t{1} << 30; // write() counts in int32
    for (std::size_t at = 0; at < data.size();) {
        const auto n = std::min(data.size() - at, kMostPerWrite);
        int32 written = 0;
        if (const auto result = stream->write(data.data() + at, static_cast<int32>(n), &written);
            result != kResultOk)
            return result;
        at += n;
    }
    return kResultOk;
}

tresult PLUGIN_API PulpVst3Processor::setState(IBStream* stream) {
    // Read all data from stream
    std::vector<uint8_t> data;
    char buf[4096];
    int32 read_count = 0;
    tresult read = kResultOk;
    while ((read = stream->read(buf, sizeof(buf), &read_count)) == kResultOk && read_count > 0) {
        data.insert(data.end(), buf, buf + read_count);
    }
    if (!processor_) return kResultFalse;
    // A preset/session restore rewrites every parameter on the MAIN thread —
    // the same thread the editor writes from — so the thread check alone cannot
    // tell it apart from a user edit. Marking the scope is what stops the whole
    // restore being echoed back at the host as a burst of editor automation.
    //
    // Scoped to cover the setParamNormalized loop below as well, not just the
    // deserialize: those writes are equally the host's, not the user's.
    const ScopedHostParameterWrite host_write;

    plugin_state_io::StateKeeper::Loading loading(state_keeper_, store_, *processor_);
    // Streams end with kResultOk or kResultFalse. Anything else is an error, and
    // bytes cut short by one are not the host's state to apply or give back.
    if (read != kResultOk && read != kResultFalse) {
        loading.do_not_keep();
        return kResultFalse;
    }
    {
        // Hosts call setState while the plug-in is active and rendering, so
        // hold the gate across the restore: acquiring it proves no audio
        // callback is inside process(), which is the condition
        // Processor::deserialize_plugin_state() is documented to run under.
        auto restore_lock = state_restore_gate_.lock_for_restore();
        if (!state_keeper_.load(data, store_, *processor_, loading))
            return kResultFalse;
    }

    // Sync the VST3 parameter objects to the restored values. Only the
    // objects: the store already holds the restored values, and writing them
    // back through a normalized round trip could change their last bit.
    for (const auto& param : store_.all_params()) {
        SingleComponentEffect::setParamNormalized(
            static_cast<ParamID>(param.id),
            state::host_normalized_from_value(param, store_.get_value(param.id)));
    }
    // The restored selection is the current program. A host that now replays it
    // changes nothing, so the restored values win over the preset.
    if (program_list_active_) {
        const float saved = store_.get_value(detail::kVst3ProgramChangeParamId);
        const auto index = std::min<std::size_t>(
            saved > 0.0f ? static_cast<std::size_t>(saved + 0.5f) : 0, programs_.size() - 1);
        program_index_.store(static_cast<std::int64_t>(index), std::memory_order_relaxed);
        program_applied_.store(true, std::memory_order_relaxed);
    }
    return kResultOk;
}

} // namespace pulp::format::vst3
