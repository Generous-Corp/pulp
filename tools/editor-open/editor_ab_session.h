// Opening, closing and reopening the editor, the first-content wait, and the script reader.
// Part of pulp-editor-ab-probe: included by editor_ab_probe.mm inside its anonymous namespace,
// in order (editor_ab_record.h, editor_ab_capture.h, editor_ab_session.h), so each sees the
// declarations of the ones before it.
#pragma once

// ── opening and closing the editor ───────────────────────────────────────────
struct OpenResult {
    int gen = 0;
    bool attach_ok = false;
    double attached_ms = -1, first_frame_ms = -1, first_content_ms = -1;
    std::string via;
    int attach_frames = -1;
    NSSize size = NSZeroSize;
};
bool g_editor_open = false;
// One wait for first content, whatever draws the editor: a non-blank frame presented from an
// in-window layer of this open, or a CPU drawRect: whose rendering is not blank. An editor that
// has taken no in-window drawable by 500 ms is asked to display, again every 250 ms, until
// content or the 3 s deadline (a CPU editor whose display cycle does not run off-screen); a
// draw the probe forced reports "forced".
void wait_first_content(double t0, int gen) {
    const double deadline = t0 + 3000;
    int seen = 0;
    double next_force = t0 + 500;
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_content.at >= 0)
                break;
        }
        if (now_ms() >= deadline)
            break;
        pump(1); // CGImage contents are judged as they are set (probe_set_contents)
        if (g_open_cpu_draws != seen) {
            seen = g_open_cpu_draws;
            const double end = g_last_cpu_draw_end;
            const bool forced = g_last_cpu_draw_forced;
            if (!root_blank())
                note_content(end, forced ? "forced" : "cpu", gen);
            continue;
        }
        if (now_ms() >= next_force && g_open_inwin_drawables == 0) {
            g_forcing = true;
            [g_root display];
            g_forcing = false;
            next_force = now_ms() + 250;
        }
    }
    g_seek_content = false;
}
// Create the editor, place it in the off-screen window (made on first use) and wait for its
// first content. attach_ok is false when the plug-in offers no editor or refuses the parent.
OpenResult open_editor_now(Plugin* pl) {
    OpenResult r;
    const double t0 = now_ms();
    r.gen = ++g_gen;
    g_open_inwin_drawables = 0;
    g_open_cpu_draws = 0;
    g_open_cpu_contents = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_content = {r.gen, -1, ""};
        g_open_frames[r.gen] = {};
        g_attach_frames = 0;
    }
    g_seek_content = true;
    auto stop = [&] {
        g_seek_content = false;
        std::lock_guard<std::mutex> lk(g_mu);
        r.attach_frames = g_attach_frames;
        g_attach_frames = -1;
    };
    // Creating and attaching the editor drain their own pool, as a host's event loop does: a
    // plug-in's autoreleased references to its view must not outlive the call into main()'s
    // pool, or every closed editor reads as leaked. The view is not held past attach.
    bool have_view = false, attached = false, first = false;
    @autoreleasepool {
        NSView* v = pl->open_editor(&r.size);
        have_view = v != nil;
        if (have_view) {
            first = g_window == nil;
            if (first) {
                g_window = [[EditorAbWindow alloc]
                    initWithContentRect:NSMakeRect(-30000, -30000, r.size.width, r.size.height)
                              styleMask:NSWindowStyleMaskBorderless
                                backing:NSBackingStoreBuffered
                                  defer:NO];
                [g_window setReleasedWhenClosed:NO];
                g_root = g_window.contentView;
            } else {
                [g_window setContentSize:r.size];
                [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
            }
            attached = pl->attach_into(g_window.contentView);
            ++g_tree_rev;
            if (!attached) {
                pl->close_editor();
                for (NSView* sub in [g_window.contentView.subviews copy])
                    [sub removeFromSuperview];
            }
        }
    }
    if (!have_view || !attached) {
        stop();
        return r;
    }
    // Hooking the view tree and ordering the window in also autorelease references to the editor's
    // views (AppKit's key-view loop sorts them into an array), so they drain in their own pools:
    // otherwise the first open's editor outlives its close until the probe exits.
    @autoreleasepool {
        hook_draw_rect(g_window.contentView);
        judge_existing_contents(g_window.contentView, r.gen, now_ms());
    }
    stop();
    g_seek_content = true; // stop() ended the attach count; the content wait continues
    if (first)
        @autoreleasepool {
            [g_window orderFrontRegardless];
            [g_window setFrameOrigin:NSMakePoint(-30000, -30000)];
        }
    r.attach_ok = true;
    g_editor_open = true;
    r.attached_ms = now_ms() - t0;
    wait_first_content(t0, r.gen);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_content.at >= 0) {
            r.first_content_ms = g_content.at - t0;
            r.via = g_content.via;
        }
        if (g_cur)
            for (double t : g_cur->drawables)
                if (t >= t0) {
                    r.first_frame_ms = t - t0;
                    break;
                }
    }
    return r;
}
// Close the editor and take its views out of the window. Draining the autorelease pool matters:
// main() runs inside one pool, and without it every closed editor would look leaked.
// Returns the wall time of the close (the plug-in's destroy plus taking its views out), or -1 when
// no editor was open.
double close_editor_now(Plugin* pl) {
    ++g_gen;
    g_target = nil; // the last hit view; holding it would keep the old editor
    if (!g_editor_open)
        return -1;
    g_editor_open = false;
    const double t0 = now_ms();
    @autoreleasepool {
        pl->close_editor();
        for (NSView* sub in [g_window.contentView.subviews copy])
            [sub removeFromSuperview];
    }
    return now_ms() - t0;
}
struct ReopenRec {
    int index = 0, gen = 0;
    bool ok = false, attach_ok = false;
    double attached_ms = -1, first_content_ms = -1, footprint_after_close_mb = -1;
    std::string first_content_via;
    int attach_frames = -1, layers_alive_after_close = -1;
};
std::vector<ReopenRec> g_reopens;

void cpu_times(double* user_ms, double* sys_ms) {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    *user_ms = ru.ru_utime.tv_sec * 1e3 + ru.ru_utime.tv_usec / 1e3;
    *sys_ms = ru.ru_stime.tv_sec * 1e3 + ru.ru_stime.tv_usec / 1e3;
}
double pct(std::vector<double> v, double q) {
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, (size_t)(q * (v.size() - 1) + 0.5))];
}
// The observations are JSON: every string goes through quote(), so a bundle path, plug-in name
// or step label holding a quote, backslash or control character stays one intact JSON string.
// Non-finite numbers are written as null.
class Json {
  public:
    std::string out;
    Json& obj(const char* k = nullptr) {
        item(k);
        out += '{';
        first_.push_back(true);
        return *this;
    }
    Json& arr(const char* k = nullptr) {
        item(k);
        out += '[';
        first_.push_back(true);
        return *this;
    }
    Json& end_obj() {
        out += '}';
        first_.pop_back();
        return *this;
    }
    Json& end_arr() {
        out += ']';
        first_.pop_back();
        return *this;
    }
    Json& str(const char* k, const std::string& v) {
        item(k);
        quote(v);
        return *this;
    }
    Json& num(const char* k, double v, int prec = 4) {
        item(k);
        if (!std::isfinite(v)) {
            out += "null";
            return *this;
        }
        char b[64];
        snprintf(b, sizeof b, "%.*f", prec, v);
        out += b;
        return *this;
    }
    // Significant digits preserve native note velocities, including subnormal values.
    Json& real(const char* k, double v) {
        item(k);
        char b[32];
        snprintf(b, sizeof b, "%.17g", v);
        out += std::isfinite(v) ? b : "null";
        return *this;
    }
    Json& integer(const char* k, long long v) {
        item(k);
        out += std::to_string(v);
        return *this;
    }
    Json& boolean(const char* k, bool v) {
        item(k);
        out += v ? "true" : "false";
        return *this;
    }

  private:
    std::vector<bool> first_{true};
    void item(const char* k) {
        if (!first_.back())
            out += ',';
        first_.back() = false;
        if (k) {
            quote(k);
            out += ':';
        }
    }
    void quote(const std::string& v) {
        out += '"';
        for (unsigned char c : v) {
            switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof b, "\\u%04x", c);
                    out += b;
                } else {
                    out += (char)c;
                }
            }
        }
        out += '"';
    }
};
// Write a whole file; false (with the reason on stderr) when it cannot be created or completed.
bool write_file(const std::string& path, const void* data, size_t n) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        fprintf(stderr, "editor-ab-probe: cannot create %s: %s\n", path.c_str(), strerror(errno));
        return false;
    }
    const bool wrote = fwrite(data, 1, n, f) == n && fflush(f) == 0 && !ferror(f);
    const bool closed = fclose(f) == 0;
    if (!wrote || !closed) {
        fprintf(stderr, "editor-ab-probe: cannot write %s\n", path.c_str());
        return false;
    }
    return true;
}
bool write_wav(const std::string& path, const std::vector<float>& l, const std::vector<float>& r,
               int rate) {
    std::vector<uint8_t> buf;
    auto put = [&](const void* p, size_t n) {
        buf.insert(buf.end(), (const uint8_t*)p, (const uint8_t*)p + n);
    };
    const uint32_t n = (uint32_t)l.size(), data = n * 2 * 4;
    auto w32 = [&](uint32_t v) { put(&v, 4); };
    auto w16 = [&](uint16_t v) { put(&v, 2); };
    put("RIFF", 4);
    w32(36 + data);
    put("WAVEfmt ", 8);
    w32(16);
    w16(3);
    w16(2);
    w32(rate);
    w32(rate * 8);
    w16(8);
    w16(32);
    put("data", 4);
    w32(data);
    for (uint32_t i = 0; i < n; ++i) {
        put(&l[i], 4);
        put(&r[i], 4);
    }
    return write_file(path, buf.data(), buf.size());
}
// State: save S0, move every automatable parameter somewhere else, restore S0, and require
// every parameter back at its S0 value. Restoring the state a plug-in already holds would pass a
// loader that restores nothing; this only passes one that actually restored.
bool check_state(Plugin* pl, std::string* note) {
    const auto s0 = pl->params();
    std::vector<uint8_t> blob;
    if (!pl->save_state(&blob, note))
        return false;
    const auto targets = pl->moved_targets(s0);
    for (auto& [id, v] : targets)
        pl->set_param(id, v);
    pump(300); // parameter changes reach a CLAP or VST3 processor on the audio thread
    const auto moved_to = pl->params();
    int moved = 0;
    for (auto& [id, v] : s0)
        if (moved_to.count(id) && std::fabs(moved_to.at(id) - v) > 1e-6)
            ++moved;
    const bool loaded = pl->load_state(blob, note);
    pump(300);
    const auto after = pl->params();
    std::string mismatched;
    int mismatch = 0;
    for (auto& [id, v] : s0)
        if (!after.count(id) || std::fabs(after.at(id) - v) > 1e-6) {
            ++mismatch;
            if (mismatch <= 8) {
                char b[96];
                snprintf(b, sizeof b, "%s%u=%g(want %g)", mismatch > 1 ? "," : "", id,
                         after.count(id) ? after.at(id) : NAN, v);
                mismatched += b;
            }
        }
    std::ostringstream n;
    n << "state bytes=" << blob.size() << " load=" << loaded << " moved=" << moved << "/"
      << targets.size() << " params_differing=" << mismatch << " ";
    if (mismatch)
        n << "mismatched " << mismatched << " ";
    if (!targets.empty() && moved == 0)
        n << "no parameter moved, restore unverified ";
    *note += n.str();
    return loaded && mismatch == 0 && (targets.empty() || moved > 0);
}

// ── script ───────────────────────────────────────────────────────────────────
// The whole script is read and checked before anything is measured, so a typo or an ambiguous
// script is an exit 2 naming its line rather than a run that silently measured something else.
struct ScriptOp {
    int line = 0;
    std::string kind;
    std::string text; // the line as written; arguments are re-read from it when the op runs
};
bool parse_number(const std::string& t, double* v) {
    if (t.empty())
        return false;
    char* end = nullptr;
    errno = 0;
    const double d = std::strtod(t.c_str(), &end);
    if (errno != 0 || end != t.c_str() + t.size() || !std::isfinite(d))
        return false;
    *v = d;
    return true;
}
bool is_interaction(const std::string& k) {
    static const char* ops[] = {"click", "rclick", "drag",        "move",   "key",
                                "text",  "scroll", "live_resize", "resize", "watch"};
    for (const char* o : ops)
        if (k == o)
            return true;
    return false;
}
// Returns false with `err` set to "script line N: ..." on the first problem.
bool parse_script(const std::string& path, std::vector<ScriptOp>* out, std::string* err) {
    std::ifstream sc(path);
    if (!sc) {
        *err = "script: cannot read " + path;
        return false;
    }
    // Each op: argument count range and, per argument, n (number) or s (word).
    struct Spec {
        size_t min, max;
        const char* types;
    };
    static const std::map<std::string, Spec> specs = {
        {"label", {1, 1, "s"}},      {"idle", {1, 1, "n"}},
        {"click", {2, 2, "nn"}},     {"rclick", {2, 2, "nn"}},
        {"drag", {6, 6, "nnnnnn"}},  {"move", {6, 6, "nnnnnn"}},
        {"resize", {2, 2, "nn"}},    {"live_resize", {6, 6, "nnnnnn"}},
        {"set_param", {2, 2, "nn"}}, {"watch", {1, 1, "n"}},
        {"snapshot", {1, 1, "s"}},   {"film_start", {1, 1, "s"}},
        {"film_stop", {0, 0, ""}},   {"sample", {3, 3, "snn"}},
        {"scroll", {4, 4, "nnnn"}},  {"reopen", {0, 2, "nn"}},
    };
    static const std::map<std::string, int> key_names = {
        {"tab", 0},       {"enter", 0},  {"return", 0}, {"escape", 0}, {"space", 0},
        {"backspace", 0}, {"delete", 0}, {"left", 0},   {"right", 0},  {"down", 0},
        {"up", 0},        {"home", 0},   {"end", 0}};
    std::set<std::string> names = {"audio_editor_closed", "editor_open", "idle_end", "state",
                                   "final_close"};
    bool labelled = false, watched = false;
    std::string step = "editor_open";
    std::string line;
    int n = 0;
    auto fail = [&](const std::string& m) {
        *err = "script line " + std::to_string(n) + ": " + m;
        return false;
    };
    while (std::getline(sc, line)) {
        ++n;
        std::istringstream in(line);
        std::string op;
        in >> op;
        if (op.empty() || op[0] == '#')
            continue;
        std::string kind = op == "right_click" ? "rclick" : op;
        if (kind == "key") {
            std::string k, m;
            if (!(in >> k))
                return fail("key needs a key name or code");
            double code = 0;
            if (!key_names.count(k) && k.size() != 1 &&
                (!parse_number(k, &code) || code < 0 || code > 127 || code != std::floor(code)))
                return fail("key '" + k + "' is not a key name, one character or a key code");
            while (in >> m)
                if (m != "shift" && m != "cmd" && m != "alt" && m != "ctrl")
                    return fail("key modifier '" + m + "' is not shift, cmd, alt or ctrl");
        } else if (kind == "text") {
            std::string rest;
            std::getline(in, rest);
            if (rest.find_first_not_of(' ') == std::string::npos)
                return fail("text needs characters to type");
        } else {
            auto it = specs.find(kind);
            if (it == specs.end())
                return fail("unknown op '" + op + "'");
            std::vector<std::string> args;
            for (std::string a; in >> a;)
                args.push_back(a);
            const Spec& sp = it->second;
            if (args.size() < sp.min || args.size() > sp.max)
                return fail(op + " takes " +
                            (sp.min == sp.max
                                 ? std::to_string(sp.min)
                                 : std::to_string(sp.min) + " to " + std::to_string(sp.max)) +
                            " argument(s), got " + std::to_string(args.size()));
            std::vector<double> v(args.size(), 0);
            for (size_t i = 0; i < args.size(); ++i)
                if (sp.types[i] == 'n' && !parse_number(args[i], &v[i]))
                    return fail(op + " argument " + std::to_string(i + 1) + " '" + args[i] +
                                "' is not a number");
            auto whole = [](double d) { return d == std::floor(d); };
            if ((kind == "drag" || kind == "move" || kind == "live_resize") &&
                (v[4] < 1 || !whole(v[4]) || v[5] < 0))
                return fail(op + " needs a whole step count of at least 1 and a step time >= 0");
            if (kind == "resize" && (v[0] <= 0 || v[1] <= 0))
                return fail("resize needs a positive size");
            if (kind == "live_resize" && (v[0] <= 0 || v[1] <= 0 || v[2] <= 0 || v[3] <= 0))
                return fail("live_resize needs positive sizes");
            if (kind == "watch" && v[0] <= 0)
                return fail("watch needs a duration above 0 ms");
            if (kind == "idle" && v[0] < 0)
                return fail("idle needs a duration >= 0 ms");
            if (kind == "sample" && (v[1] < 0 || v[2] <= 0))
                return fail("sample needs a duration >= 0 and an interval above 0 ms");
            if (kind == "set_param" && (v[0] < 0 || !whole(v[0]) || v[0] > 4294967295.0))
                return fail("set_param needs a parameter id (a whole number)");
            if (kind == "reopen" &&
                ((v.size() > 0 && (v[0] < 1 || !whole(v[0]))) || (v.size() > 1 && v[1] < 0)))
                return fail("reopen needs a whole count of at least 1 and a settle time >= 0");
            if (kind == "label") {
                const std::string& nm = args[0];
                if (nm.rfind("reopen_", 0) == 0)
                    return fail("step name '" + nm + "' is reserved for reopen steps");
                if (!names.insert(nm).second)
                    return fail("step name '" + nm + "' is already used");
                labelled = true;
                watched = false;
                step = nm;
            }
        }
        if (is_interaction(kind) && !labelled)
            return fail(op + " before the first label: input needs a labelled step");
        if (kind == "watch") {
            if (watched)
                return fail("a second watch in step '" + step + "'; give each watch its own label");
            watched = true;
        }
        out->push_back({n, kind, line});
    }
    if (sc.bad())
        return fail("read error");
    return true;
}
