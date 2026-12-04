// CLAP and AU v2 hosting for pulp-editor-ab-probe: each format through its own API (no
// pulp::host), so the probe sees what a DAW sees. Included by editor_ab_probe.mm inside its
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
    std::vector<clap_event_param_value_t> params;
    std::vector<const clap_event_header_t*> list;
};
uint32_t in_size(const clap_input_events_t* l) {
    return (uint32_t)((ClapEvents*)l->ctx)->list.size();
}
const clap_event_header_t* in_get(const clap_input_events_t* l, uint32_t i) {
    return ((ClapEvents*)l->ctx)->list[i];
}
bool out_push(const clap_output_events_t*, const clap_event_header_t*) {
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
        auto* d = f->get_plugin_descriptor(f, 0);
        desc_name = d->name;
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
    bool prepare(double rate, uint32_t block) override {
        return p->activate(p, rate, 1, block) && p->start_processing(p);
    }
    void process(float** in, float** out, uint32_t n, bool note_on, bool note_off) override {
        ClapEvents ev;
        if (note_on || note_off) {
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
        for (auto& e : ev.notes)
            ev.list.push_back(&e.header);
        for (auto& e : ev.params)
            ev.list.push_back(&e.header);
        clap_input_events_t ie{&ev, in_size, in_get};
        clap_output_events_t oe{nullptr, out_push};
        clap_audio_buffer_t ib{in, nullptr, 2, 0, 0}, ob{out, nullptr, 2, 0, 0};
        clap_process_t pr{};
        pr.steady_time = -1;
        pr.frames_count = n;
        pr.transport = nullptr;
        pr.audio_inputs = &ib;
        pr.audio_outputs = &ob;
        pr.audio_inputs_count = 1;
        pr.audio_outputs_count = 1;
        pr.in_events = &ie;
        pr.out_events = &oe;
        p->process(p, &pr);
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
    bool resize_editor(double w, double h, std::string* note) override {
        uint32_t aw = (uint32_t)w, ah = (uint32_t)h;
        const bool can = gui->can_resize ? gui->can_resize(p) : false;
        if (gui->adjust_size)
            gui->adjust_size(p, &aw, &ah);
        // Host order: resize the parent first, then tell the plug-in. The other order lets the
        // window's autoresizing grow the already-resized plug-in view a second time.
        [g_window setContentSize:NSMakeSize(aw, ah)];
        [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        const bool ok = gui->set_size(p, aw, ah);
        std::ostringstream n;
        n << "can_resize=" << can << " set_size(" << aw << "x" << ah << ")=" << ok << " ";
        *note += n.str();
        return ok;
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
        NSDictionary* comp = [info[@"AudioComponents"] firstObject];
        if (!comp)
            return false;
        auto fourcc = [](NSString* s) {
            const char* c = s.UTF8String;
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
    bool prepare(double rate, uint32_t block) override {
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
        AudioUnitSetProperty(au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &f,
                             sizeof(f));
        if (desc.componentType != kAudioUnitType_MusicDevice) {
            AudioUnitSetProperty(au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f,
                                 sizeof(f));
            AURenderCallbackStruct cb{au_input, this};
            AudioUnitSetProperty(au, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0,
                                 &cb, sizeof(cb));
        }
        UInt32 mf = block;
        AudioUnitSetProperty(au, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global,
                             0, &mf, sizeof(mf));
        return AudioUnitInitialize(au) == noErr;
    }
    double sample_time = 0;
    void process(float** in, float** out, uint32_t n, bool note_on, bool note_off) override {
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
        AudioUnitRender(au, &fl, &ts, 0, n, (AudioBufferList*)&abl);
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
    bool resize_editor(double w, double h, std::string* note) override {
        [g_window setContentSize:NSMakeSize(w, h)];
        [view setFrameSize:NSMakeSize(w, h)];
        [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        std::ostringstream n;
        n << "au view now " << (int)view.frame.size.width << "x" << (int)view.frame.size.height
          << " ";
        *note += n.str();
        return true;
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
        CFDataRef data = CFPropertyListCreateData(nullptr, pl, kCFPropertyListBinaryFormat_v1_0,
                                                  0, nullptr);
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
        CFPropertyListRef pl =
            data ? CFPropertyListCreateWithData(nullptr, data, kCFPropertyListImmutable, nullptr,
                                                nullptr)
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
