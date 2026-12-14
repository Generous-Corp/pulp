#pragma once

// Settling a scripted editor's document before the frame that shows it.
//
// A Vellum editor attaches in a few milliseconds and presents the tree it has
// then; a scripted document is still unevaluated, or evaluated but still owing
// settle rounds (commits that need host frames). Left to the display link,
// each of those rounds waits for a frame. settle_first_frame() runs them back
// to back instead, bounded the same way Pulp UI's content-first open is
// (ViewBridge::kFirstFrameSettleRounds and kFirstFrameSettleBudgetMs), so the
// next frame shows the settled document.
//
// No Vellum include: the session and the pump are template parameters, so the
// bounds can be tested without a Vellum SDK.

#include <chrono>
#include <cstdlib>
#include <string>

namespace pulp::vellum {

struct FirstFrameSettleBounds {
    /// At most this many settle rounds (pump calls).
    int max_rounds = 8;
    /// No round starts once this much time has passed since the rounds began
    /// (after the pending document was evaluated).
    std::chrono::milliseconds budget{120};
};

struct FirstFrameSettleResult {
    /// The document was still pending and settle_first_frame() evaluated it.
    bool completed_pending_load = false;
    /// complete_pending_load() reported a failure; `error` holds its message.
    bool load_failed = false;
    std::string error;
    /// Pump calls made.
    int rounds = 0;
    /// The time budget stopped the rounds while the document still settled.
    bool budget_exhausted = false;
    /// The round cap stopped the rounds while the document still settled.
    bool rounds_exhausted = false;
    /// The pump asked to stop (the editor closed under it).
    bool stopped_by_pump = false;
};

/// The bounds a first-frame settle uses. `PULP_VELLUM_FIRST_FRAME_SETTLE_ROUNDS`
/// overrides the round cap (0 runs no rounds and only evaluates a pending
/// document); it exists so a measurement can show what the rounds themselves
/// cost. Read once per process.
inline FirstFrameSettleBounds first_frame_settle_bounds() {
    static const FirstFrameSettleBounds bounds = [] {
        FirstFrameSettleBounds b;
        if (const char* v = std::getenv("PULP_VELLUM_FIRST_FRAME_SETTLE_ROUNDS")) {
            char* end = nullptr;
            const long n = std::strtol(v, &end, 10);
            if (end != v && *end == '\0' && n >= 0 && n <= 64)
                b.max_rounds = static_cast<int>(n);
        }
        return b;
    }();
    return bounds;
}

/// Evaluate `session`'s pending document, then call `pump` while the session
/// is settling, within `bounds`. `Session` provides `document_load_pending()`,
/// `complete_pending_load(std::string*)` and `settling()`, as
/// `vellum::view::ScriptedEditorSession` does. `pump` advances the editor one
/// frame's worth of idle work (it must poll the session) and returns false to
/// stop, for example when the editor closed during it; after a false return
/// the session is not touched again. `still_open` is asked once the pending
/// document has been evaluated (script that may close the editor or replace
/// its session); false ends the settle there, as a false pump does. `Clock` is
/// injectable for tests.
template <typename Session, typename Pump, typename Clock = std::chrono::steady_clock,
          typename StillOpen = bool (*)()>
FirstFrameSettleResult settle_first_frame(
    Session& session, Pump&& pump, FirstFrameSettleBounds bounds = {},
    StillOpen&& still_open = +[] { return true; }) {
    FirstFrameSettleResult result;
    if (session.document_load_pending()) {
        result.completed_pending_load = true;
        if (!session.complete_pending_load(&result.error))
            result.load_failed = true;
    }
    if (result.completed_pending_load && !still_open()) {
        result.stopped_by_pump = true;
        return result;
    }
    // The budget covers the rounds, not the evaluation, as in ViewBridge.
    const auto started = Clock::now();
    while (session.settling()) {
        if (result.rounds >= bounds.max_rounds) {
            result.rounds_exhausted = true;
            break;
        }
        if (Clock::now() - started >= bounds.budget) {
            result.budget_exhausted = true;
            break;
        }
        ++result.rounds;
        if (!pump()) {
            result.stopped_by_pump = true;
            break;
        }
    }
    return result;
}

} // namespace pulp::vellum
