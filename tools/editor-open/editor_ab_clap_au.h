// CLAP and AU v2 hosting for pulp-editor-ab-probe: each format through its own API (no
// pulp::host), so the probe sees what a DAW sees. Included by editor_ab_record.h inside the probe's
// anonymous namespace, after the Plugin interface and the globals these use (g_window,
// under_root and the CLAP host struct); the VST3 counterpart is editor_ab_vst3.h.
#pragma once

// ── CLAP ─────────────────────────────────────────────────────────────────────
const clap_plugin_t* g_clap = nullptr;
const void* host_get_ext(const clap_host_t*, const char*) {
    return nullptr;
}
void host_noop(const clap_host_t*) {}
void host_callback(const clap_host_t*) {
    dispatch_async(dispatch_get_main_queue(), ^{
      if (g_clap)
          g_clap->on_main_thread(g_clap);
    });
}
clap_host_t g_host{CLAP_VERSION, nullptr,   "pulp-editor-ab-probe", "pulp", "", "1.0", host_get_ext,
                   host_noop,    host_noop, host_callback};

struct ClapEvents {
    std::vector<clap_event_note_t> notes;
    std::vector<clap_event_midi_t> midi;
    std::vector<clap_event_midi2_t> midi2;
    std::vector<clap_event_param_value_t> params;
    std::vector<const clap_event_header_t*> list;
};
uint32_t in_size(const clap_input_events_t* l) {
    return (uint32_t)((ClapEvents*)l->ctx)->list.size();
}
const clap_event_header_t* in_get(const clap_input_events_t* l, uint32_t i) {
    return ((ClapEvents*)l->ctx)->list[i];
}
// A bounded copy of the supported output. Unrepresentable events invalidate the observation
// instead of making an unknown stream look like an empty one.
struct ClapOutput {
    static constexpr size_t kCaptureBytes = 4 * 1024 * 1024;
    std::vector<MidiOutEvent> events;
    size_t remaining_bytes = kCaptureBytes;
    bool complete = true;
    uint32_t frames = 0;
    int ports = 0;
};
bool out_push(const clap_output_events_t* l, const clap_event_header_t* h) {
    auto* out = (ClapOutput*)l->ctx;
    if (!out)
        return true;
    auto unsupported = [&]() {
        out->complete = false;
        return false;
    };
    if (!h || h->size < sizeof(*h) || h->space_id != CLAP_CORE_EVENT_SPACE_ID)
        return unsupported();
    if (h->type == CLAP_EVENT_PARAM_VALUE || h->type == CLAP_EVENT_PARAM_MOD ||
        h->type == CLAP_EVENT_PARAM_GESTURE_BEGIN || h->type == CLAP_EVENT_PARAM_GESTURE_END)
        return true;
    if (h->time >= out->frames || out->events.size() >= 4096)
        return unsupported();
    auto reserve_capture = [&](size_t elements) {
        const size_t bytes = sizeof(MidiRec) + elements * sizeof(double);
        if (bytes > out->remaining_bytes) {
            out->remaining_bytes = 0;
            return unsupported();
        }
        out->remaining_bytes -= bytes;
        return true;
    };
    MidiOutEvent event{h->time, -1, "", {}};
    switch (h->type) {
    case CLAP_EVENT_NOTE_ON:
    case CLAP_EVENT_NOTE_OFF: {
        if (h->size < sizeof(clap_event_note_t))
            return unsupported();
        const auto* e = (const clap_event_note_t*)h;
        const bool note_on = h->type == CLAP_EVENT_NOTE_ON;
        const int address_min = note_on ? 0 : -1;
        if (e->note_id < -1 || e->channel < address_min || e->channel > 15 ||
            e->key < address_min || e->key > 127 || !std::isfinite(e->velocity) ||
            e->velocity < 0 || e->velocity > 1)
            return unsupported();
        if (!reserve_capture(4))
            return false;
        event.port = e->port_index;
        event.kind = note_on ? "note-on" : "note-off";
        event.data = {(double)e->note_id, (double)e->channel, (double)e->key, e->velocity};
        break;
    }
    case CLAP_EVENT_MIDI: {
        if (h->size < sizeof(clap_event_midi_t))
            return unsupported();
        const auto* e = (const clap_event_midi_t*)h;
        if (!reserve_capture(3))
            return false;
        event.port = e->port_index;
        event.kind = "midi";
        event.data.assign(e->data, e->data + 3);
        break;
    }
    case CLAP_EVENT_MIDI_SYSEX: {
        if (h->size < sizeof(clap_event_midi_sysex_t))
            return unsupported();
        const auto* e = (const clap_event_midi_sysex_t*)h;
        if (!e->buffer || e->size == 0 || e->size > 65536)
            return unsupported();
        if (!reserve_capture(e->size))
            return false;
        event.port = e->port_index;
        event.kind = "sysex";
        event.data.assign(e->buffer, e->buffer + e->size);
        break;
    }
    case CLAP_EVENT_MIDI2: {
        if (h->size < sizeof(clap_event_midi2_t))
            return unsupported();
        const auto* e = (const clap_event_midi2_t*)h;
        if (!reserve_capture(4))
            return false;
        event.port = e->port_index;
        event.kind = "midi2";
        event.data.assign(e->data, e->data + 4);
        break;
    }
    default:
        return unsupported();
    }
    if (event.port < 0 || event.port >= out->ports)
        return unsupported();
    out->events.push_back(std::move(event));
    return true;
}

struct ClapPlugin : Plugin {
    void* lib = nullptr;
    const clap_plugin_entry_t* entry = nullptr;
    const clap_plugin_t* p = nullptr;
    const clap_plugin_params_t* pext = nullptr;
    const clap_plugin_gui_t* gui = nullptr;
    const clap_plugin_latency_t* lat = nullptr;
    const clap_plugin_state_t* state = nullptr;
    std::string desc_name;
    std::mutex param_mu;
    std::vector<std::pair<uint32_t, double>> pending; // param sets to send on the audio thread

    bool load(const std::string& bundle) override {
        NSBundle* nb = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundle.c_str()]];
        lib = nb.executablePath ? dlopen(nb.executablePath.UTF8String, RTLD_NOW | RTLD_LOCAL)
                                : nullptr;
        if (!lib)
            return false;
        entry = (const clap_plugin_entry_t*)dlsym(lib, "clap_entry");
        if (!entry || !entry->init(bundle.c_str()))
            return false;
        auto* f = (const clap_plugin_factory_t*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
        if (!f || !f->get_plugin_count || !f->get_plugin_descriptor || !f->create_plugin) {
            fprintf(stderr, "editor-ab-probe: no CLAP plug-in factory\n");
            return false;
        }
        const clap_plugin_descriptor_t* d =
            f->get_plugin_count(f) > 0 ? f->get_plugin_descriptor(f, 0) : nullptr;
        if (!d || !d->id) {
            fprintf(stderr, "editor-ab-probe: the CLAP factory lists no plug-in\n");
            return false;
        }
        desc_name = d->name ? d->name : "";
        p = f->create_plugin(f, &g_host, d->id);
        g_clap = p;
        if (!p || !p->init(p))
            return false;
        pext = (const clap_plugin_params_t*)p->get_extension(p, CLAP_EXT_PARAMS);
        gui = (const clap_plugin_gui_t*)p->get_extension(p, CLAP_EXT_GUI);
        lat = (const clap_plugin_latency_t*)p->get_extension(p, CLAP_EXT_LATENCY);
        state = (const clap_plugin_state_t*)p->get_extension(p, CLAP_EXT_STATE);
        return true;
    }
    std::string name() override {
        return desc_name;
    }
    double latency_samples() override {
        return lat ? (double)lat->get(p) : -1;
    }
    // Audio ports: the main input (if any) and the main output must be stereo; other ports get
    // silent inputs and scratch outputs of their own channel counts. A plug-in with no audio
    // output is measured only when it has note output ports (a MIDI-only plug-in); its audio is
    // silence and its output is the MIDI it emits.
    std::vector<uint32_t> in_ch, out_ch;
    std::vector<float> scratch;
    ClapOutput midi_out;
    std::vector<uint32_t> input_dialects;
    bool mpe_configured = false;
    int note_in = 0, note_out = 0;
    bool take_midi_out(std::vector<MidiOutEvent>* out) override {
        out->swap(midi_out.events);
        midi_out.events.clear();
        return midi_out.complete;
    }
    std::vector<std::string> midi_input_dialects() const override {
        std::vector<std::string> dialects;
        for (uint32_t dialect : input_dialects) {
            switch (dialect) {
            case CLAP_NOTE_DIALECT_CLAP:
                dialects.push_back("clap");
                break;
            case CLAP_NOTE_DIALECT_MIDI:
                dialects.push_back("midi1");
                break;
            case CLAP_NOTE_DIALECT_MIDI_MPE:
                dialects.push_back("mpe");
                break;
            case CLAP_NOTE_DIALECT_MIDI2:
                dialects.push_back("midi2");
                break;
            }
        }
        return dialects;
    }
    BusLayout bus_layout() override {
        return {in_ch.empty() ? 0 : (int)in_ch[0],
                out_ch.empty() ? 0 : (int)out_ch[0],
                note_in,
                note_out,
                in_ch,
                out_ch};
    }
    bool prepare(double rate, uint32_t block, std::string* err) override {
        if (auto* np = (const clap_plugin_note_ports_t*)p->get_extension(p, CLAP_EXT_NOTE_PORTS)) {
            note_in = (int)np->count(p, true);
            note_out = (int)np->count(p, false);
        }
        // No audio-ports extension means no audio ports.
        auto* ap = (const clap_plugin_audio_ports_t*)p->get_extension(p, CLAP_EXT_AUDIO_PORTS);
        for (bool is_in : {true, false}) {
            auto& ch = is_in ? in_ch : out_ch;
            for (uint32_t i = 0, n = ap ? ap->count(p, is_in) : 0; i < n; ++i) {
                clap_audio_port_info_t info{};
                if (!ap->get(p, i, is_in, &info)) {
                    *err = std::string("audio port ") + (is_in ? "in " : "out ") +
                           std::to_string(i) + " has no info";
                    return false;
                }
                ch.push_back(info.channel_count);
            }
        }
        if (out_ch.empty() && note_out > 0) {
            auto* np = (const clap_plugin_note_ports_t*)p->get_extension(p, CLAP_EXT_NOTE_PORTS);
            for (int i = 0; i < note_in; ++i) {
                clap_note_port_info_t info{};
                if (!np->get(p, (uint32_t)i, true, &info)) {
                    *err = "note input port has no info";
                    return false;
                }
                const uint32_t supported = info.supported_dialects &
                                           (CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI |
                                            CLAP_NOTE_DIALECT_MIDI_MPE | CLAP_NOTE_DIALECT_MIDI2);
                uint32_t dialect = info.preferred_dialect & supported;
                if (!dialect || (dialect & (dialect - 1)))
                    dialect = supported & (~supported + 1);
                if (!dialect) {
                    *err = "note input port has no supported probe dialect";
                    return false;
                }
                input_dialects.push_back(dialect);
            }
        } else if (out_ch.empty() || out_ch[0] != 2) {
            *err = out_ch.empty() ? "no audio output port and no note output port"
                                  : "main output has " + std::to_string(out_ch[0]) +
                                        " channels; the probe renders stereo";
            return false;
        }
        if (!in_ch.empty() && in_ch[0] != 1 && in_ch[0] != 2) {
            *err = "main input has " + std::to_string(in_ch[0]) +
                   " channels; the probe supports mono or stereo";
            return false;
        }
        uint32_t extra = 0;
        for (size_t i = 1; i < in_ch.size(); ++i)
            extra += in_ch[i];
        for (size_t i = 1; i < out_ch.size(); ++i)
            extra += out_ch[i];
        scratch.assign((size_t)extra * block, 0.f);
        if (!p->activate(p, rate, 1, block)) {
            *err = "activate failed";
            return false;
        }
        if (!p->start_processing(p)) {
            *err = "start_processing failed";
            return false;
        }
        return true;
    }
    bool process(float** in, float** out, uint32_t n, bool note_on, bool note_off) override {
        ClapEvents ev;
        if (note_on || note_off) {
            if (!out_ch.empty()) {
                clap_event_note_t e{};
                e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID,
                            (uint16_t)(note_on ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF), 0};
                e.note_id = -1;
                e.port_index = 0;
                e.channel = 0;
                e.key = 60;
                e.velocity = 0.8;
                ev.notes.push_back(e);
            }
            for (size_t port = 0; port < input_dialects.size(); ++port) {
                const uint32_t dialect = input_dialects[port];
                if (dialect == CLAP_NOTE_DIALECT_MIDI || dialect == CLAP_NOTE_DIALECT_MIDI_MPE) {
                    auto push = [&](uint8_t status, uint8_t data1, uint8_t data2) {
                        clap_event_midi_t e{};
                        e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI, 0};
                        e.port_index = (uint16_t)port;
                        e.data[0] = status;
                        e.data[1] = data1;
                        e.data[2] = data2;
                        ev.midi.push_back(e);
                    };
                    const bool mpe = dialect == CLAP_NOTE_DIALECT_MIDI_MPE;
                    if (mpe && !mpe_configured) {
                        // RPN 6 configures a lower MPE zone with one member on channel 2.
                        push(0xb0, 101, 0);
                        push(0xb0, 100, 6);
                        push(0xb0, 6, 1);
                    }
                    push((note_on ? 0x90 : 0x80) | (mpe ? 1 : 0), 60, note_on ? 100 : 0);
                } else if (dialect == CLAP_NOTE_DIALECT_MIDI2) {
                    clap_event_midi2_t e{};
                    e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI2, 0};
                    e.port_index = (uint16_t)port;
                    e.data[0] = note_on ? 0x40903c00u : 0x40803c00u;
                    e.data[1] = note_on ? 0xc9920000u : 0;
                    ev.midi2.push_back(e);
                } else {
                    clap_event_note_t e{};
                    e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID,
                                (uint16_t)(note_on ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF), 0};
                    e.note_id = -1;
                    e.port_index = (int16_t)port;
                    e.channel = 0;
                    e.key = 60;
                    e.velocity = note_on ? 100.0 / 127.0 : 0.0;
                    ev.notes.push_back(e);
                }
            }
            mpe_configured = true;
        }
        {
            std::lock_guard<std::mutex> lk(param_mu);
            for (auto& [id, v] : pending) {
                clap_event_param_value_t e{};
                e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
                e.param_id = id;
                e.cookie = nullptr;
                e.note_id = -1;
                e.port_index = -1;
                e.channel = -1;
                e.key = -1;
                e.value = v;
                ev.params.push_back(e);
            }
            pending.clear();
        }
        if (out_ch.empty())
            for (auto& e : ev.params)
                ev.list.push_back(&e.header);
        for (auto& e : ev.notes)
            ev.list.push_back(&e.header);
        for (auto& e : ev.midi)
            ev.list.push_back(&e.header);
        for (auto& e : ev.midi2)
            ev.list.push_back(&e.header);
        if (!out_ch.empty())
            for (auto& e : ev.params)
                ev.list.push_back(&e.header);
        clap_input_events_t ie{&ev, in_size, in_get};
        midi_out.events.clear();
        midi_out.complete = true;
        midi_out.frames = n;
        midi_out.ports = note_out;
        clap_output_events_t oe{out_ch.empty() && note_out > 0 ? &midi_out : nullptr, out_push};
        if (out_ch.empty()) {
            std::fill(out[0], out[0] + n, 0.f);
            std::fill(out[1], out[1] + n, 0.f);
        }
        std::vector<clap_audio_buffer_t> ib(in_ch.size()), ob(out_ch.size());
        std::vector<std::vector<float*>> chans(in_ch.size() + out_ch.size());
        size_t off = 0;
        for (size_t i = 0; i < in_ch.size() + out_ch.size(); ++i) {
            const bool is_in = i < in_ch.size();
            const size_t port = is_in ? i : i - in_ch.size();
            const uint32_t nc = is_in ? in_ch[port] : out_ch[port];
            auto& c = chans[i];
            if (port == 0) {
                if (is_in && nc == 1)
                    c = {in[0]};
                else
                    c = {is_in ? in[0] : out[0], is_in ? in[1] : out[1]};
            } else
        }
            else
                for (uint32_t k = 0; k < nc; ++k, off += n) {
                    c.push_back(scratch.data() + off);
                    if (is_in)
                        std::fill(c.back(), c.back() + n, 0.f);
                }
            (is_in ? ib[port] : ob[port]) = {c.data(), nullptr, nc, 0, 0};
        }
        clap_process_t pr{};
        pr.steady_time = -1;
        pr.frames_count = n;
        pr.transport = nullptr;
        pr.audio_inputs = ib.empty() ? nullptr : ib.data();
        pr.audio_outputs = ob.empty() ? nullptr : ob.data();
        pr.audio_inputs_count = (uint32_t)ib.size();
        pr.audio_outputs_count = (uint32_t)ob.size();
        pr.in_events = &ie;
        pr.out_events = &oe;
        return p->process(p, &pr) != CLAP_PROCESS_ERROR;
    }
    std::map<uint32_t, double> params() override {
        std::map<uint32_t, double> m;
        if (!pext)
            return m;
        for (uint32_t i = 0, n = pext->count(p); i < n; ++i) {
            clap_param_info_t info{};
            double v = 0;
            if (pext->get_info(p, i, &info) && pext->get_value(p, info.id, &v))
                m[info.id] = v;
        }
        return m;
    }
    bool set_param(uint32_t id, double v) override {
        std::lock_guard<std::mutex> lk(param_mu);
        pending.push_back({id, v});
        return true;
    }
    NSView* open_editor(NSSize* size) override {
        if (!gui || !gui->is_api_supported(p, CLAP_WINDOW_API_COCOA, false) ||
            !gui->create(p, CLAP_WINDOW_API_COCOA, false))
            return nil;
        uint32_t w = 0, h = 0;
        gui->get_size(p, &w, &h);
        *size = NSMakeSize(w, h);
        return (NSView*)[NSNull null]; // CLAP parents into the caller's view
    }
    bool attach_into(NSView* parent) override {
        clap_window_t cw{CLAP_WINDOW_API_COCOA, {}};
        cw.cocoa = (__bridge void*)parent;
        return gui->set_parent(p, &cw) && gui->show(p);
    }
    Resize resize_editor(double w, double h, std::string* note) override {
        if (!gui->can_resize || !gui->set_size || !gui->can_resize(p)) {
            *note += "can_resize=0 ";
            return Resize::unsupported;
        }
        uint32_t aw = (uint32_t)w, ah = (uint32_t)h;
        if (gui->adjust_size)
            gui->adjust_size(p, &aw, &ah);
        // Host order: resize the parent first, then tell the plug-in. The other order lets the
        // window's autoresizing grow the already-resized plug-in view a second time.
        [g_window setContentSize:NSMakeSize(aw, ah)];
        [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        const bool ok = gui->set_size(p, aw, ah);
        std::ostringstream n;
        n << "set_size(" << aw << "x" << ah << ")=" << ok << " ";
        *note += n.str();
        if (ok)
            return Resize::ok;
        // Refused: put the window back around the size the editor kept.
        uint32_t cw = 0, ch = 0;
        if (gui->get_size(p, &cw, &ch)) {
            [g_window setContentSize:NSMakeSize(cw, ch)];
            [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        }
        return Resize::rejected;
    }
    void close_editor() override {
        if (gui) {
            gui->hide(p);
            gui->destroy(p);
        }
    }
    bool save_state(std::vector<uint8_t>* blob, std::string* note) override {
        if (!state) {
            *note += "no state ext ";
            return false;
        }
        clap_ostream_t os{blob, [](const clap_ostream_t* s, const void* b, uint64_t n) -> int64_t {
                              auto* v = (std::vector<uint8_t>*)s->ctx;
                              v->insert(v->end(), (const uint8_t*)b, (const uint8_t*)b + n);
                              return (int64_t)n;
                          }};
        if (!state->save(p, &os)) {
            *note += "save failed ";
            return false;
        }
        return true;
    }
    bool load_state(const std::vector<uint8_t>& blob, std::string* note) override {
        struct R {
            const std::vector<uint8_t>* v;
            size_t pos;
        } r{&blob, 0};
        clap_istream_t is{&r, [](const clap_istream_t* s, void* b, uint64_t n) -> int64_t {
                              auto* rr = (R*)s->ctx;
                              const uint64_t k = std::min<uint64_t>(n, rr->v->size() - rr->pos);
                              memcpy(b, rr->v->data() + rr->pos, k);
                              rr->pos += k;
                              return (int64_t)k;
                          }};
        if (!state || !state->load(p, &is)) {
            *note += "load failed ";
            return false;
        }
        return true;
    }
    std::map<uint32_t, double> moved_targets(const std::map<uint32_t, double>& cur) override {
        std::map<uint32_t, double> m;
        if (!pext)
            return m;
        for (uint32_t i = 0, n = pext->count(p); i < n; ++i) {
            clap_param_info_t info{};
            if (!pext->get_info(p, i, &info) || !(info.flags & CLAP_PARAM_IS_AUTOMATABLE) ||
                (info.flags & CLAP_PARAM_IS_READONLY) || !cur.count(info.id) ||
                !(info.max_value > info.min_value))
                continue;
            const double v = cur.at(info.id);
            m[info.id] = v - info.min_value < (info.max_value - info.min_value) / 2
                             ? info.max_value
                             : info.min_value;
        }
        return m;
    }
    void shutdown() override {
        p->stop_processing(p);
        p->deactivate(p);
        p->destroy(p);
        g_clap = nullptr;
        entry->deinit();
    }
};

// ── AU v2 ────────────────────────────────────────────────────────────────────
OSStatus au_input(void* ref, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 n,
                  AudioBufferList* io);
struct AuPlugin : Plugin {
    AudioComponentDescription desc{};
    AudioUnit au = nullptr;
    float** cur_in = nullptr;
    std::string nm;
    NSView* view = nil;
    bool load(const std::string& bundle) override {
        // Register the bundle's components with this process only (no install).
        CFURLRef url = (__bridge CFURLRef)
            [NSURL fileURLWithPath:[NSString stringWithUTF8String:bundle.c_str()]];
        CFBundleRef b = CFBundleCreate(nullptr, url);
        if (!b || !CFBundleLoadExecutable(b))
            return false;
        NSDictionary* info = (__bridge NSDictionary*)CFBundleGetInfoDictionary(b);
        id comps = info[@"AudioComponents"];
        NSDictionary* comp = [comps isKindOfClass:[NSArray class]] ? [comps firstObject] : nil;
        if (![comp isKindOfClass:[NSDictionary class]]) {
            fprintf(stderr, "editor-ab-probe: no AudioComponents entry\n");
            return false;
        }
        // type, subtype and manufacturer must each be four ASCII characters, and name and
        // factoryFunction strings, before any of them is read.
        for (NSString* k in
             @[ @"type", @"subtype", @"manufacturer", @"name", @"factoryFunction" ]) {
            id v = comp[k];
            const bool code =
                ![k isEqualToString:@"name"] && ![k isEqualToString:@"factoryFunction"];
            if (![v isKindOfClass:[NSString class]] ||
                (code && strlen([(NSString*)v UTF8String]) != 4) ||
                (!code && [(NSString*)v length] == 0)) {
                fprintf(stderr, "editor-ab-probe: AudioComponents %s is missing or malformed\n",
                        k.UTF8String);
                return false;
            }
        }
        auto fourcc = [](NSString* s) {
            const unsigned char* c = (const unsigned char*)s.UTF8String;
            return (OSType)((c[0] << 24) | (c[1] << 16) | (c[2] << 8) | c[3]);
        };
        desc.componentType = fourcc(comp[@"type"]);
        desc.componentSubType = fourcc(comp[@"subtype"]);
        desc.componentManufacturer = fourcc(comp[@"manufacturer"]);
        nm = [comp[@"name"] UTF8String];
        NSString* factory = comp[@"factoryFunction"];
        auto fn = (AudioComponentFactoryFunction)CFBundleGetFunctionPointerForName(
            b, (__bridge CFStringRef)factory);
        if (!fn)
            return false;
        AudioComponent c =
            AudioComponentRegister(&desc, (__bridge CFStringRef)comp[@"name"], 0, fn);
        if (!c)
            return false;
        return AudioComponentInstanceNew(c, &au) == noErr;
    }
    std::string name() override {
        return nm;
    }
    double latency_samples() override {
        Float64 lat = 0;
        UInt32 sz = sizeof(lat);
        if (AudioUnitGetProperty(au, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &lat,
                                 &sz) != noErr)
            return -1;
        return lat * 48000.0;
    }
    bool prepare(double rate, uint32_t block, std::string* err) override {
        auto set = [&](const char* what, AudioUnitPropertyID id, AudioUnitScope scope,
                       const void* v, UInt32 sz) {
            const OSStatus st = AudioUnitSetProperty(au, id, scope, 0, v, sz);
            if (st != noErr)
                *err = std::string(what) + " refused (" + std::to_string((int)st) + ")";
            return st == noErr;
        };
        AudioStreamBasicDescription f{};
        f.mSampleRate = rate;
        f.mFormatID = kAudioFormatLinearPCM;
        f.mFormatFlags = (AudioFormatFlags)kAudioFormatFlagsNativeFloatPacked |
                         (AudioFormatFlags)kAudioFormatFlagIsNonInterleaved;
        f.mBytesPerPacket = 4;
        f.mFramesPerPacket = 1;
        f.mBytesPerFrame = 4;
        f.mChannelsPerFrame = 2;
        f.mBitsPerChannel = 32;
        if (!set("stereo output format", kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output,
                 &f, sizeof(f)))
            return false;
        if (desc.componentType != kAudioUnitType_MusicDevice) {
            AURenderCallbackStruct cb{au_input, this};
            if (!set("stereo input format", kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                     &f, sizeof(f)) ||
                !set("input render callback", kAudioUnitProperty_SetRenderCallback,
                     kAudioUnitScope_Input, &cb, sizeof(cb)))
                return false;
        }
        UInt32 mf = block;
        if (!set("maximum frames per slice", kAudioUnitProperty_MaximumFramesPerSlice,
                 kAudioUnitScope_Global, &mf, sizeof(mf)))
            return false;
        const OSStatus st = AudioUnitInitialize(au);
        if (st != noErr) {
            *err = "AudioUnitInitialize failed (" + std::to_string((int)st) + ")";
            return false;
        }
        return true;
    }
    double sample_time = 0;
    bool process(float** in, float** out, uint32_t n, bool note_on, bool note_off) override {
        cur_in = in;
        if (desc.componentType == kAudioUnitType_MusicDevice) {
            if (note_on)
                MusicDeviceMIDIEvent(au, 0x90, 60, 100, 0);
            if (note_off)
                MusicDeviceMIDIEvent(au, 0x80, 60, 0, 0);
        }
        AudioTimeStamp ts{};
        ts.mSampleTime = sample_time;
        ts.mFlags = kAudioTimeStampSampleTimeValid;
        sample_time += n;
        struct {
            UInt32 n;
            AudioBuffer b[2];
        } abl{2, {{1, n * 4, out[0]}, {1, n * 4, out[1]}}};
        AudioUnitRenderActionFlags fl = 0;
        return AudioUnitRender(au, &fl, &ts, 0, n, (AudioBufferList*)&abl) == noErr;
    }
    std::map<uint32_t, double> params() override {
        std::map<uint32_t, double> m;
        UInt32 sz = 0;
        if (AudioUnitGetPropertyInfo(au, kAudioUnitProperty_ParameterList, kAudioUnitScope_Global,
                                     0, &sz, nullptr) != noErr)
            return m;
        std::vector<AudioUnitParameterID> ids(sz / sizeof(AudioUnitParameterID));
        AudioUnitGetProperty(au, kAudioUnitProperty_ParameterList, kAudioUnitScope_Global, 0,
                             ids.data(), &sz);
        for (auto id : ids) {
            AudioUnitParameterValue v = 0;
            if (AudioUnitGetParameter(au, id, kAudioUnitScope_Global, 0, &v) == noErr)
                m[id] = v;
        }
        return m;
    }
    bool set_param(uint32_t id, double v) override {
        return AudioUnitSetParameter(au, id, kAudioUnitScope_Global, 0, (AudioUnitParameterValue)v,
                                     0) == noErr;
    }
    NSView* open_editor(NSSize* size) override {
        UInt32 sz = 0;
        Boolean w = false;
        if (AudioUnitGetPropertyInfo(au, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0, &sz,
                                     &w) != noErr ||
            sz == 0)
            return nil;
        std::vector<uint8_t> buf(sz);
        if (AudioUnitGetProperty(au, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0,
                                 buf.data(), &sz) != noErr)
            return nil;
        auto* ci = (AudioUnitCocoaViewInfo*)buf.data();
        NSBundle* vb = [NSBundle bundleWithURL:(__bridge NSURL*)ci->mCocoaAUViewBundleLocation];
        Class cls = [vb classNamed:(__bridge NSString*)ci->mCocoaAUViewClass[0]];
        id<AUCocoaUIBase> f = [[cls alloc] init];
        view = [f uiViewForAudioUnit:au withSize:NSZeroSize];
        if (!view)
            return nil;
        *size = view.frame.size;
        return view;
    }
    bool attach_into(NSView* parent) override {
        [parent addSubview:view];
        return true;
    }
    // An AU v2 Cocoa view is sized by its host; a view that keeps another size refused.
    Resize resize_editor(double w, double h, std::string* note) override {
        [g_window setContentSize:NSMakeSize(w, h)];
        [view setFrameSize:NSMakeSize(w, h)];
        [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        const NSSize got = view.frame.size;
        std::ostringstream n;
        n << "au view now " << (int)got.width << "x" << (int)got.height << " ";
        *note += n.str();
        if (std::fabs(got.width - w) < 0.5 && std::fabs(got.height - h) < 0.5)
            return Resize::ok;
        [g_window setContentSize:got];
        [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        return Resize::rejected;
    }
    void close_editor() override {
        [view removeFromSuperview];
        view = nil;
    }
    bool save_state(std::vector<uint8_t>* blob, std::string* note) override {
        CFPropertyListRef pl = nullptr;
        UInt32 sz = sizeof(pl);
        if (AudioUnitGetProperty(au, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &pl,
                                 &sz) != noErr ||
            !pl) {
            *note += "ClassInfo get failed ";
            return false;
        }
        CFDataRef data =
            CFPropertyListCreateData(nullptr, pl, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
        CFRelease(pl);
        if (!data) {
            *note += "ClassInfo not serializable ";
            return false;
        }
        const UInt8* b = CFDataGetBytePtr(data);
        blob->assign(b, b + CFDataGetLength(data));
        CFRelease(data);
        return true;
    }
    bool load_state(const std::vector<uint8_t>& blob, std::string* note) override {
        CFDataRef data = CFDataCreate(nullptr, blob.data(), (CFIndex)blob.size());
        CFPropertyListRef pl = data ? CFPropertyListCreateWithData(
                                          nullptr, data, kCFPropertyListImmutable, nullptr, nullptr)
                                    : nullptr;
        if (data)
            CFRelease(data);
        if (!pl) {
            *note += "ClassInfo not readable ";
            return false;
        }
        const OSStatus st = AudioUnitSetProperty(au, kAudioUnitProperty_ClassInfo,
                                                 kAudioUnitScope_Global, 0, &pl, sizeof(pl));
        CFRelease(pl);
        if (st != noErr) {
            *note += "ClassInfo restore failed (" + std::to_string((int)st) + ") ";
            return false;
        }
        return true;
    }
    std::map<uint32_t, double> moved_targets(const std::map<uint32_t, double>& cur) override {
        std::map<uint32_t, double> m;
        for (auto& [id, v] : cur) {
            AudioUnitParameterInfo info{};
            UInt32 sz = sizeof(info);
            if (AudioUnitGetProperty(au, kAudioUnitProperty_ParameterInfo, kAudioUnitScope_Global,
                                     id, &info, &sz) != noErr ||
                !(info.flags & kAudioUnitParameterFlag_IsWritable) ||
                !(info.maxValue > info.minValue))
                continue;
            m[id] = v - info.minValue < (info.maxValue - info.minValue) / 2 ? info.maxValue
                                                                            : info.minValue;
        }
        return m;
    }
    void shutdown() override {
        AudioUnitUninitialize(au);
        AudioComponentInstanceDispose(au);
    }
};
OSStatus au_input(void* ref, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 n,
                  AudioBufferList* io) {
    auto* a = (AuPlugin*)ref;
    for (UInt32 c = 0; c < io->mNumberBuffers && c < 2; ++c)
        memcpy(io->mBuffers[c].mData, a->cur_in[c], n * 4);
    return noErr;
}
