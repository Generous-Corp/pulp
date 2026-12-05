// VST3 path for pulp-editor-ab-probe: loads a .vst3 bundle in-process (no install, no scan), runs its
// IAudioProcessor on the probe's audio thread and attaches its IPlugView into the probe window.
// Included by pulp-editor-ab-probe.mm after the Plugin interface; uses only pluginterfaces plus the SDK's
// IID definitions, with minimal host-side objects (event list, parameter changes, memory stream).
#pragma once
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivsthostapplication.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"

namespace editor_ab_vst3 {
using namespace Steinberg;
using namespace Steinberg::Vst;

// Host objects live as long as the plug-in, so reference counting is a no-op.
#define EDITOR_AB_NO_REFCOUNT                                                                      \
    uint32 PLUGIN_API addRef() override {                                                          \
        return 1;                                                                                  \
    }                                                                                              \
    uint32 PLUGIN_API release() override {                                                         \
        return 1;                                                                                  \
    }

struct HostApp : IHostApplication {
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (FUnknownPrivate::iidEqual(iid, IHostApplication::iid) ||
            FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
            *obj = this;
            return kResultOk;
        }
        *obj = nullptr;
        return kNoInterface;
    }
    EDITOR_AB_NO_REFCOUNT
    tresult PLUGIN_API getName(String128 name) override {
        const char* n = "pulp-editor-ab-probe";
        for (int i = 0; i < 128; ++i) {
            name[i] = (char16)n[i];
            if (!n[i])
                break;
        }
        return kResultOk;
    }
    tresult PLUGIN_API createInstance(TUID, TUID, void** obj) override {
        *obj = nullptr;
        return kResultFalse;
    }
};

struct Events : IEventList {
    std::vector<Event> ev;
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (FUnknownPrivate::iidEqual(iid, IEventList::iid)) {
            *obj = this;
            return kResultOk;
        }
        *obj = nullptr;
        return kNoInterface;
    }
    EDITOR_AB_NO_REFCOUNT
    int32 PLUGIN_API getEventCount() override {
        return (int32)ev.size();
    }
    tresult PLUGIN_API getEvent(int32 i, Event& e) override {
        if (i < 0 || i >= (int32)ev.size())
            return kResultFalse;
        e = ev[i];
        return kResultOk;
    }
    tresult PLUGIN_API addEvent(Event& e) override {
        ev.push_back(e);
        return kResultOk;
    }
};

struct Queue final : IParamValueQueue {
    ParamID id = 0;
    std::vector<std::pair<int32, ParamValue>> pts;
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (FUnknownPrivate::iidEqual(iid, IParamValueQueue::iid)) {
            *obj = this;
            return kResultOk;
        }
        *obj = nullptr;
        return kNoInterface;
    }
    EDITOR_AB_NO_REFCOUNT
    ParamID PLUGIN_API getParameterId() override {
        return id;
    }
    int32 PLUGIN_API getPointCount() override {
        return (int32)pts.size();
    }
    tresult PLUGIN_API getPoint(int32 i, int32& off, ParamValue& v) override {
        if (i < 0 || i >= (int32)pts.size())
            return kResultFalse;
        off = pts[i].first;
        v = pts[i].second;
        return kResultOk;
    }
    tresult PLUGIN_API addPoint(int32 off, ParamValue v, int32& idx) override {
        pts.push_back({off, v});
        idx = (int32)pts.size() - 1;
        return kResultOk;
    }
};

struct Changes : IParameterChanges {
    std::deque<Queue> q; // deque: stable addresses while growing
    size_t used = 0;
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (FUnknownPrivate::iidEqual(iid, IParameterChanges::iid)) {
            *obj = this;
            return kResultOk;
        }
        *obj = nullptr;
        return kNoInterface;
    }
    EDITOR_AB_NO_REFCOUNT
    void clear() {
        used = 0;
    }
    int32 PLUGIN_API getParameterCount() override {
        return (int32)used;
    }
    IParamValueQueue* PLUGIN_API getParameterData(int32 i) override {
        return (i >= 0 && (size_t)i < used) ? &q[i] : nullptr;
    }
    IParamValueQueue* PLUGIN_API addParameterData(const ParamID& id, int32& idx) override {
        for (size_t i = 0; i < used; ++i)
            if (q[i].id == id) {
                idx = (int32)i;
                return &q[i];
            }
        if (used == q.size())
            q.emplace_back();
        Queue& r = q[used];
        r.id = id;
        r.pts.clear();
        idx = (int32)used++;
        return &r;
    }
};

struct MemStream : IBStream {
    std::vector<uint8_t> data;
    int64 pos = 0;
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (FUnknownPrivate::iidEqual(iid, IBStream::iid) ||
            FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
            *obj = this;
            return kResultOk;
        }
        *obj = nullptr;
        return kNoInterface;
    }
    EDITOR_AB_NO_REFCOUNT
    tresult PLUGIN_API read(void* b, int32 n, int32* got) override {
        const int64 k = std::max<int64>(0, std::min<int64>(n, (int64)data.size() - pos));
        if (k)
            memcpy(b, data.data() + pos, (size_t)k);
        pos += k;
        if (got)
            *got = (int32)k;
        return kResultOk;
    }
    tresult PLUGIN_API write(void* b, int32 n, int32* put) override {
        if (pos + n > (int64)data.size())
            data.resize((size_t)(pos + n));
        memcpy(data.data() + pos, b, (size_t)n);
        pos += n;
        if (put)
            *put = n;
        return kResultOk;
    }
    tresult PLUGIN_API seek(int64 p, int32 mode, int64* res) override {
        if (mode == kIBSeekSet)
            pos = p;
        else if (mode == kIBSeekCur)
            pos += p;
        else
            pos = (int64)data.size() + p;
        pos = std::max<int64>(0, pos);
        if (res)
            *res = pos;
        return kResultOk;
    }
    tresult PLUGIN_API tell(int64* p) override {
        if (p)
            *p = pos;
        return kResultOk;
    }
};

// The plug-in asks the host to resize through IPlugFrame; the probe follows the request.
struct Frame : IPlugFrame {
    std::string* log = nullptr;
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (FUnknownPrivate::iidEqual(iid, IPlugFrame::iid)) {
            *obj = this;
            return kResultOk;
        }
        *obj = nullptr;
        return kNoInterface;
    }
    EDITOR_AB_NO_REFCOUNT
    tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* r) override {
        if (!r)
            return kInvalidArgument;
        if (g_window) {
            [g_window setContentSize:NSMakeSize(r->getWidth(), r->getHeight())];
            [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        }
        if (view)
            view->onSize(r);
        return kResultOk;
    }
};

typedef bool (*BundleEntryFn)(CFBundleRef);
typedef bool (*BundleExitFn)();
typedef IPluginFactory*(PLUGIN_API* GetFactoryFn)();

} // namespace editor_ab_vst3

struct Vst3Plugin : Plugin {
    CFBundleRef cfb = nullptr;
    editor_ab_vst3::BundleExitFn bexit = nullptr;
    Steinberg::IPluginFactory* factory = nullptr;
    Steinberg::Vst::IComponent* comp = nullptr;
    Steinberg::Vst::IAudioProcessor* proc = nullptr;
    Steinberg::Vst::IEditController* ctl = nullptr;
    Steinberg::IPlugView* pv = nullptr;
    bool separate_ctl = false;
    editor_ab_vst3::HostApp host;
    editor_ab_vst3::Frame frame;
    editor_ab_vst3::Events events, out_events;
    editor_ab_vst3::Changes changes, out_changes;
    std::string nm;
    std::mutex param_mu;
    std::vector<std::pair<uint32_t, double>> pending;
    int32_t n_in = 0, n_out = 0;
    double rate_ = 48000;
    int64_t sample_pos = 0;
    NSView* holder = nil;

    bool load(const std::string& bundle) override {
        using namespace Steinberg;
        using namespace Steinberg::Vst;
        CFURLRef url = (__bridge CFURLRef)
            [NSURL fileURLWithPath:[NSString stringWithUTF8String:bundle.c_str()]];
        cfb = CFBundleCreate(nullptr, url);
        if (!cfb || !CFBundleLoadExecutable(cfb))
            return false;
        auto entry = (editor_ab_vst3::BundleEntryFn)CFBundleGetFunctionPointerForName(
            cfb, CFSTR("bundleEntry"));
        bexit = (editor_ab_vst3::BundleExitFn)CFBundleGetFunctionPointerForName(
            cfb, CFSTR("bundleExit"));
        auto gf = (editor_ab_vst3::GetFactoryFn)CFBundleGetFunctionPointerForName(
            cfb, CFSTR("GetPluginFactory"));
        if (!gf || (entry && !entry(cfb)))
            return false;
        factory = gf();
        if (!factory)
            return false;
        for (int32 i = 0, n = factory->countClasses(); i < n; ++i) {
            PClassInfo ci{};
            if (factory->getClassInfo(i, &ci) != kResultOk ||
                strcmp(ci.category, kVstAudioEffectClass) != 0)
                continue;
            nm = ci.name;
            if (factory->createInstance(ci.cid, IComponent::iid, (void**)&comp) != kResultOk ||
                !comp)
                return false;
            break;
        }
        if (!comp || comp->initialize(&host) != kResultOk)
            return false;
        if (comp->queryInterface(IAudioProcessor::iid, (void**)&proc) != kResultOk || !proc)
            return false;
        if (comp->queryInterface(IEditController::iid, (void**)&ctl) != kResultOk || !ctl) {
            TUID cid;
            if (comp->getControllerClassId(cid) == kResultOk &&
                factory->createInstance(cid, IEditController::iid, (void**)&ctl) == kResultOk &&
                ctl) {
                separate_ctl = true;
                ctl->initialize(&host);
                editor_ab_vst3::MemStream s;
                if (comp->getState(&s) == kResultOk) {
                    s.seek(0, IBStream::kIBSeekSet, nullptr);
                    ctl->setComponentState(&s);
                }
            } else {
                ctl = nullptr;
            }
        }
        return true;
    }
    std::string name() override {
        return nm;
    }
    double latency_samples() override {
        return proc ? (double)proc->getLatencySamples() : -1;
    }
    bool prepare(double rate, uint32_t block, std::string* err) override {
        using namespace Steinberg;
        using namespace Steinberg::Vst;
        rate_ = rate;
        n_in = comp->getBusCount(kAudio, kInput);
        n_out = comp->getBusCount(kAudio, kOutput);
        if (n_out < 1) {
            *err = "no audio output bus";
            return false;
        }
        std::vector<SpeakerArrangement> ins(n_in, SpeakerArr::kStereo),
            outs(n_out, SpeakerArr::kStereo);
        if (proc->setBusArrangements(ins.data(), n_in, outs.data(), n_out) != kResultTrue) {
            // Refused: the plug-in keeps its own arrangement, which must still be stereo on the
            // main buses the probe renders through.
            SpeakerArrangement a = 0;
            if (proc->getBusArrangement(kOutput, 0, a) != kResultTrue || a != SpeakerArr::kStereo ||
                (n_in > 0 && (proc->getBusArrangement(kInput, 0, a) != kResultTrue ||
                              a != SpeakerArr::kStereo))) {
                *err = "stereo bus arrangement refused";
                return false;
            }
        }
        if (n_in > 0 && comp->activateBus(kAudio, kInput, 0, true) != kResultOk) {
            *err = "activateBus(main input) failed";
            return false;
        }
        if (comp->activateBus(kAudio, kOutput, 0, true) != kResultOk) {
            *err = "activateBus(main output) failed";
            return false;
        }
        for (int32 i = 1; i < n_in; ++i)
            comp->activateBus(kAudio, kInput, i, false);
        for (int32 i = 1; i < n_out; ++i)
            comp->activateBus(kAudio, kOutput, i, false);
        if (comp->getBusCount(kEvent, kInput) > 0)
            comp->activateBus(kEvent, kInput, 0, true);
        ProcessSetup ps{kRealtime, kSample32, (int32)block, rate};
        if (proc->setupProcessing(ps) != kResultOk) {
            *err = "setupProcessing failed";
            return false;
        }
        if (comp->setActive(true) != kResultOk) {
            *err = "setActive failed";
            return false;
        }
        const tresult sp = proc->setProcessing(true);
        if (sp != kResultOk && sp != kNotImplemented) {
            *err = "setProcessing failed";
            return false;
        }
        return true;
    }
    bool process(float** in, float** out, uint32_t n, bool note_on, bool note_off) override {
        using namespace Steinberg;
        using namespace Steinberg::Vst;
        events.ev.clear();
        changes.clear();
        out_events.ev.clear();
        out_changes.clear();
        if (note_on || note_off) {
            Event e{};
            e.busIndex = 0;
            e.sampleOffset = 0;
            if (note_on) {
                e.type = Event::kNoteOnEvent;
                e.noteOn.channel = 0;
                e.noteOn.pitch = 60;
                e.noteOn.velocity = 0.8f;
                e.noteOn.noteId = -1;
            } else {
                e.type = Event::kNoteOffEvent;
                e.noteOff.channel = 0;
                e.noteOff.pitch = 60;
                e.noteOff.velocity = 0.f;
                e.noteOff.noteId = -1;
            }
            events.ev.push_back(e);
        }
        {
            std::lock_guard<std::mutex> lk(param_mu);
            for (auto& [id, v] : pending) {
                int32 qi = 0, pi = 0;
                if (auto* q = changes.addParameterData(id, qi))
                    q->addPoint(0, v, pi);
            }
            pending.clear();
        }
        // Extra buses stay connected with null channel buffers would be invalid; give them silence.
        static thread_local std::vector<float> zero;
        if (zero.size() < n)
            zero.assign(n, 0.f);
        static thread_local std::vector<float> scratch;
        if (scratch.size() < n * 2)
            scratch.assign(n * 2, 0.f);
        std::vector<AudioBusBuffers> ib(n_in), ob(n_out);
        std::vector<float*> zin(2, zero.data()), sout = {scratch.data(), scratch.data() + n};
        for (int32 i = 0; i < n_in; ++i) {
            ib[i].numChannels = 2;
            ib[i].channelBuffers32 = i == 0 ? in : zin.data();
        }
        for (int32 i = 0; i < n_out; ++i) {
            ob[i].numChannels = 2;
            ob[i].channelBuffers32 = i == 0 ? out : sout.data();
        }
        ProcessContext ctx{};
        ctx.sampleRate = rate_;
        ctx.projectTimeSamples = sample_pos;
        ctx.tempo = 120;
        ctx.timeSigNumerator = 4;
        ctx.timeSigDenominator = 4;
        ctx.state =
            ProcessContext::kPlaying | ProcessContext::kTempoValid | ProcessContext::kTimeSigValid;
        ProcessData d{};
        d.processMode = kRealtime;
        d.symbolicSampleSize = kSample32;
        d.numSamples = (int32)n;
        d.numInputs = n_in;
        d.numOutputs = n_out;
        d.inputs = n_in ? ib.data() : nullptr;
        d.outputs = n_out ? ob.data() : nullptr;
        d.inputParameterChanges = &changes;
        d.outputParameterChanges = &out_changes;
        d.inputEvents = &events;
        d.outputEvents = &out_events;
        d.processContext = &ctx;
        const bool ok = proc->process(d) == kResultOk;
        sample_pos += n;
        return ok;
    }
    std::map<uint32_t, double> params() override {
        std::map<uint32_t, double> m;
        if (!ctl)
            return m;
        for (Steinberg::int32 i = 0, n = ctl->getParameterCount(); i < n; ++i) {
            Steinberg::Vst::ParameterInfo pi{};
            if (ctl->getParameterInfo(i, pi) == Steinberg::kResultOk)
                m[pi.id] = ctl->getParamNormalized(pi.id);
        }
        return m;
    }
    bool set_param(uint32_t id, double v) override {
        if (ctl)
            ctl->setParamNormalized(id, v);
        std::lock_guard<std::mutex> lk(param_mu);
        pending.push_back({id, v});
        return true;
    }
    NSView* open_editor(NSSize* size) override {
        using namespace Steinberg;
        if (!ctl)
            return nil;
        pv = ctl->createView(Vst::ViewType::kEditor);
        if (!pv || pv->isPlatformTypeSupported(kPlatformTypeNSView) != kResultTrue)
            return nil;
        ViewRect r{};
        pv->getSize(&r);
        *size = NSMakeSize(r.getWidth(), r.getHeight());
        pv->setFrame(&frame);
        return (NSView*)[NSNull null]; // VST3 parents into the caller's view, like CLAP
    }
    bool attach_into(NSView* parent) override {
        return pv && pv->attached((__bridge void*)parent, Steinberg::kPlatformTypeNSView) ==
                         Steinberg::kResultOk;
    }
    Resize resize_editor(double w, double h, std::string* note) override {
        using namespace Steinberg;
        if (!pv || pv->canResize() != kResultTrue) {
            *note += "canResize=0 ";
            return Resize::unsupported;
        }
        ViewRect r(0, 0, (int32)w, (int32)h);
        pv->checkSizeConstraint(&r);
        [g_window setContentSize:NSMakeSize(r.getWidth(), r.getHeight())];
        [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        const bool ok = pv->onSize(&r) == kResultOk;
        std::ostringstream n;
        n << "onSize(" << r.getWidth() << "x" << r.getHeight() << ")=" << ok << " ";
        *note += n.str();
        if (ok)
            return Resize::ok;
        ViewRect cur{};
        if (pv->getSize(&cur) == kResultOk) {
            [g_window setContentSize:NSMakeSize(cur.getWidth(), cur.getHeight())];
            [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        }
        return Resize::rejected;
    }
    void close_editor() override {
        if (pv) {
            pv->removed();
            pv->setFrame(nullptr);
            pv->release();
            pv = nullptr;
        }
    }
    bool save_state(std::vector<uint8_t>* blob, std::string* note) override {
        editor_ab_vst3::MemStream s;
        if (comp->getState(&s) != Steinberg::kResultOk) {
            *note += "getState failed ";
            return false;
        }
        blob->assign(s.data.begin(), s.data.end());
        return true;
    }
    bool load_state(const std::vector<uint8_t>& blob, std::string* note) override {
        using namespace Steinberg;
        editor_ab_vst3::MemStream s;
        s.data.assign(blob.begin(), blob.end());
        s.seek(0, IBStream::kIBSeekSet, nullptr);
        if (comp->setState(&s) != kResultOk) {
            *note += "setState failed ";
            return false;
        }
        if (separate_ctl && ctl) {
            s.seek(0, IBStream::kIBSeekSet, nullptr);
            const tresult cr = ctl->setComponentState(&s);
            if (cr != kResultOk && cr != kNotImplemented) {
                *note += "setComponentState failed ";
                return false;
            }
        }
        return true;
    }
    std::map<uint32_t, double> moved_targets(const std::map<uint32_t, double>& cur) override {
        std::map<uint32_t, double> m;
        if (!ctl)
            return m;
        for (Steinberg::int32 i = 0, n = ctl->getParameterCount(); i < n; ++i) {
            Steinberg::Vst::ParameterInfo pi{};
            if (ctl->getParameterInfo(i, pi) != Steinberg::kResultOk ||
                !(pi.flags & Steinberg::Vst::ParameterInfo::kCanAutomate) ||
                (pi.flags & Steinberg::Vst::ParameterInfo::kIsReadOnly) || !cur.count(pi.id))
                continue;
            m[pi.id] = cur.at(pi.id) < 0.5 ? 1.0 : 0.0;
        }
        return m;
    }
    void shutdown() override {
        if (proc)
            proc->setProcessing(false);
        if (comp)
            comp->setActive(false);
        if (separate_ctl && ctl) {
            ctl->terminate();
            ctl->release();
        } else if (ctl)
            ctl->release();
        if (proc)
            proc->release();
        if (comp) {
            comp->terminate();
            comp->release();
        }
        if (bexit)
            bexit();
    }
};
