#include "host_track_info_state.hpp"

#include <map>
#include <utility>

namespace pulp::format {
namespace detail {

namespace {

// Per-instance state lives beside Processor, not in it, so sizeof(Processor)
// is unchanged. Leaked so a processor destroyed during static teardown still
// finds the table.
struct HostTrackInfoTable {
    std::mutex mutex;
    std::map<const void*, std::shared_ptr<HostTrackInfoState>> states;
};

HostTrackInfoTable& table() {
    static auto* instance = new HostTrackInfoTable;
    return *instance;
}

} // namespace

std::shared_ptr<HostTrackInfoState> find_state(const void* owner) {
    std::lock_guard<std::mutex> lock(table().mutex);
    const auto it = table().states.find(owner);
    return it == table().states.end() ? nullptr : it->second;
}

std::shared_ptr<HostTrackInfoState> obtain_state(const void* owner) {
    std::lock_guard<std::mutex> lock(table().mutex);
    auto& slot = table().states[owner];
    if (!slot)
        slot = std::make_shared<HostTrackInfoState>();
    return slot;
}

void release_host_track_info(const void* owner) {
    // Destroyed after the lock is released: what the callbacks captured may use
    // another processor's state as it goes away.
    std::shared_ptr<HostTrackInfoState> doomed;
    std::lock_guard<std::mutex> lock(table().mutex);
    const auto it = table().states.find(owner);
    if (it == table().states.end())
        return;
    doomed = std::move(it->second);
    table().states.erase(it);
}

} // namespace detail

namespace {

constexpr char32_t kReplacement = 0xFFFD;

bool is_removed(char32_t c) {
    return c < 0x20 || (c >= 0x7F && c <= 0x9F) || c == 0x2028 || c == 0x2029;
}

// Appends `c` unless it would pass `max_bytes`. Returns false once full.
bool append_code_point(std::string& out, char32_t c, std::size_t max_bytes) {
    if (is_removed(c))
        return true;
    const std::size_t length = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    if (out.size() + length > max_bytes)
        return false;
    if (length == 1) {
        out.push_back(static_cast<char>(c));
        return true;
    }
    static constexpr unsigned char kLead[] = {0, 0, 0xC0, 0xE0, 0xF0};
    out.push_back(static_cast<char>(kLead[length] | (c >> (6 * (length - 1)))));
    for (std::size_t i = length - 1; i-- > 0;)
        out.push_back(static_cast<char>(0x80 | ((c >> (6 * i)) & 0x3F)));
    return true;
}

} // namespace

std::string sanitize_host_string(std::string_view text, std::size_t max_bytes) {
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<unsigned char>(text[i]);
        if (lead == 0)
            break;
        std::size_t length = 0;
        char32_t c = 0;
        char32_t lowest = 0;
        if (lead < 0x80) {
            length = 1;
            c = lead;
        } else if ((lead & 0xE0) == 0xC0) {
            length = 2;
            c = lead & 0x1F;
            lowest = 0x80;
        } else if ((lead & 0xF0) == 0xE0) {
            length = 3;
            c = lead & 0x0F;
            lowest = 0x800;
        } else if ((lead & 0xF8) == 0xF0) {
            length = 4;
            c = lead & 0x07;
            lowest = 0x10000;
        }
        std::size_t used = 1;
        while (used < length && i + used < text.size() &&
               (static_cast<unsigned char>(text[i + used]) & 0xC0) == 0x80) {
            c = (c << 6) | (static_cast<unsigned char>(text[i + used]) & 0x3F);
            ++used;
        }
        const bool valid = length != 0 && used == length && c >= lowest && c <= 0x10FFFF &&
                           !(c >= 0xD800 && c <= 0xDFFF);
        if (!append_code_point(out, valid ? c : kReplacement, max_bytes))
            break;
        i += used;
    }
    return out;
}

std::string sanitize_host_string_utf16(const char16_t* text, std::size_t max_units,
                                       std::size_t max_bytes) {
    std::string out;
    if (!text)
        return out;
    for (std::size_t i = 0; i < max_units && text[i] != 0; ++i) {
        char32_t c = text[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < max_units && text[i + 1] >= 0xDC00 &&
            text[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (static_cast<char32_t>(text[i + 1]) - 0xDC00);
            ++i;
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            c = kReplacement;
        }
        if (!append_code_point(out, c, max_bytes))
            break;
    }
    return out;
}

HostTrackInfoSubscription::HostTrackInfoSubscription(HostTrackInfoSubscription&& other) noexcept
    : state_(std::move(other.state_)), id_(std::exchange(other.id_, 0)) {}

HostTrackInfoSubscription&
HostTrackInfoSubscription::operator=(HostTrackInfoSubscription&& other) noexcept {
    if (this != &other) {
        reset();
        state_ = std::move(other.state_);
        id_ = std::exchange(other.id_, 0);
    }
    return *this;
}

HostTrackInfoSubscription::~HostTrackInfoSubscription() {
    reset();
}

void HostTrackInfoSubscription::reset() noexcept {
    if (auto state = state_.lock()) {
        // Destroy the callback outside `mutex`: its captures may own another
        // subscription.
        std::shared_ptr<std::function<void(const HostTrackInfo&)>> doomed;
        std::shared_ptr<std::function<void(const std::string&)>> doomed_name;
        std::unique_lock<std::mutex> lock(state->mutex);
        for (auto it = state->listeners.begin(); it != state->listeners.end(); ++it) {
            if (it->id == id_) {
                doomed = std::move(it->callback);
                state->listeners.erase(it);
                break;
            }
        }
        for (auto it = state->name_listeners.begin(); it != state->name_listeners.end(); ++it) {
            if (it->id == id_) {
                doomed_name = std::move(it->callback);
                state->name_listeners.erase(it);
                break;
            }
        }
        lock.unlock();
        // Wait for a call already running on another thread.
        std::lock_guard<std::recursive_mutex> delivery(state->delivery_mutex);
    }
    state_.reset();
    id_ = 0;
}

} // namespace pulp::format
