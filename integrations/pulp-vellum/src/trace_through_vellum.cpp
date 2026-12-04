// trace_through_vellum.cpp: pulp::runtime::Tracing in a tracing build whose
// UI is a Vellum SDK built with tracing (PulpVellumTracing.cmake).
//
// A plug-in image holds one Perfetto runtime, the one the Vellum foundation
// library carries and exports. Pulp's own runtime library defines no
// track-event storage and no session in this build
// (PULP_TRACING_EXTERNAL_RUNTIME), and its trace macros compile against the
// foundation's registry (configure checks the Perfetto release and the
// category list). This file forwards the session API to
// vellum::runtime::Tracing, which owns initialization, the environment
// autostart (PULP_TRACE_PATH and ~/.config/pulp/trace-autostart), the attach
// refcount and the auto-flush timeout. Nothing here starts a session itself.

#include <pulp/runtime/trace_session.hpp>

#include <vellum/runtime/trace_session.hpp>

#include <cstdint>
#include <map>
#include <mutex>
#include <utility>

namespace pulp::runtime {

namespace {

namespace vr = vellum::runtime;

// The Vellum ownership behind each Pulp ownership a caller holds, by token.
std::mutex g_owned_mu;
std::map<std::uint64_t, vr::TraceOwnership> g_owned;
std::uint64_t g_next_token = 0;

TraceStopResult to_pulp(const vr::TraceStopResult& stopped) {
    TraceStopResult result;
    result.ok = stopped.ok;
    result.path = stopped.path;
    result.trace_bytes = stopped.trace_bytes;
    return result;
}

TraceStartStatus to_pulp(vr::TraceStartStatus status) {
    switch (status) {
    case vr::TraceStartStatus::Started:
        return TraceStartStatus::Started;
    case vr::TraceStartStatus::AlreadyActive:
        return TraceStartStatus::AlreadyActive;
    case vr::TraceStartStatus::Unavailable:
        break;
    }
    return TraceStartStatus::Unavailable;
}

} // namespace

bool Tracing::start(const std::vector<std::string>& categories, const std::string& out_path,
                    std::uint32_t ring_kb) {
    return vr::Tracing::start(categories, out_path, ring_kb);
}

TraceStartResult Tracing::start_exclusive(const std::vector<std::string>& categories,
                                          const std::string& out_path, std::uint32_t ring_kb) {
    auto started = vr::Tracing::start_exclusive(categories, out_path, ring_kb);
    TraceStartResult result;
    result.status = to_pulp(started.status);
    if (started.status != vr::TraceStartStatus::Started || !started.ownership)
        return result;
    const std::uint64_t generation = vr::Tracing::session_generation();
    std::lock_guard<std::mutex> lk(g_owned_mu);
    const std::uint64_t token = ++g_next_token;
    g_owned.emplace(token, std::move(*started.ownership));
    result.ownership.emplace(TraceOwnership(generation, token));
    return result;
}

TraceStopResult Tracing::stop() {
    return to_pulp(vr::Tracing::stop());
}

TraceStopResult Tracing::stop_owned(const TraceOwnership& ownership) {
    std::lock_guard<std::mutex> lk(g_owned_mu);
    auto it = g_owned.find(ownership.token_);
    if (it == g_owned.end())
        return {};
    auto stopped = to_pulp(vr::Tracing::stop_owned(it->second));
    g_owned.erase(it);
    return stopped;
}

TraceOwnershipStatus Tracing::ownership_status(const TraceOwnership* ownership) {
    std::lock_guard<std::mutex> lk(g_owned_mu);
    const vr::TraceOwnership* owned = nullptr;
    if (ownership) {
        if (auto it = g_owned.find(ownership->token_); it != g_owned.end())
            owned = &it->second;
    }
    const auto status = vr::Tracing::ownership_status(owned);
    TraceOwnershipStatus result;
    result.active = status.active;
    result.owned = ownership && owned && status.owned;
    return result;
}

bool Tracing::active() {
    return vr::Tracing::active();
}
void Tracing::attach() {
    vr::Tracing::attach();
}
void Tracing::detach() {
    vr::Tracing::detach();
}
std::uint64_t Tracing::session_generation() {
    return vr::Tracing::session_generation();
}
int Tracing::attachment_count() {
    return vr::Tracing::attachment_count();
}

} // namespace pulp::runtime
