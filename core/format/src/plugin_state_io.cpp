#include <pulp/format/plugin_state_io.hpp>

#include <pulp/format/processor.hpp>
#include <pulp/runtime/assert.hpp>
#include <pulp/runtime/exceptions.hpp>
#include <pulp/runtime/log.hpp>
#include <pulp/state/store.hpp>
#include <choc/memory/choc_Endianness.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace pulp::format::plugin_state_io {
namespace {

constexpr uint8_t kStateStoreMagic[4] = {'P', 'U', 'L', 'P'};
constexpr uint8_t kEnvelopeMagic[4] = {'P', 'L', 'S', 'T'};
constexpr uint32_t kEnvelopeVersion = 1;
constexpr std::size_t kEnvelopeHeaderSize = 16;
constexpr std::size_t kEnvelopeFooterSize = 4;

struct Crc32Tables {
    uint32_t t[8][256];
};

constexpr Crc32Tables make_crc32_tables() {
    Crc32Tables tables{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int j = 0; j < 8; ++j)
            c = (c & 1u) ? (c >> 1) ^ 0xEDB88320u : (c >> 1);
        tables.t[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = tables.t[0][i];
        for (int k = 1; k < 8; ++k) {
            c = tables.t[0][c & 0xFFu] ^ (c >> 8);
            tables.t[k][i] = c;
        }
    }
    return tables;
}

constexpr Crc32Tables kCrc32Tables = make_crc32_tables();

uint32_t crc32_simple(const uint8_t* data, std::size_t len) {
    return crc32({data, len});
}

void append_u32(std::vector<uint8_t>& out, uint32_t value) {
    uint8_t bytes[4];
    choc::memory::writeLittleEndian(bytes, value);
    out.insert(out.end(), bytes, bytes + sizeof(bytes));
}

bool has_magic(std::span<const uint8_t> data, const uint8_t (&magic)[4]) {
    return data.size() >= 4
        && data[0] == magic[0]
        && data[1] == magic[1]
        && data[2] == magic[2]
        && data[3] == magic[3];
}

void clone_schema(const state::StateStore& source, state::StateStore& dest) {
    dest.set_state_version(source.state_version());
    for (const auto& group : source.all_groups()) {
        dest.add_group(group);
    }
    for (const auto& param : source.all_params()) {
        dest.add_parameter(param);
    }
    dest.copy_state_migrations_from(source);
}

struct ParsedBlob {
    std::span<const uint8_t> store_blob;
    std::span<const uint8_t> plugin_blob;
    bool store_is_newer = false;
};

constexpr std::size_t kStoreEntrySize = 8;

/// Says that the store is newer than the payload saved beside it by repeating
/// the store's last entry. StateStore never writes one ID twice, and every
/// release that reads the repeat sets the same value again.
void mark_store_newer(std::vector<uint8_t>& store_blob) {
    const auto count = choc::memory::readLittleEndian<uint32_t>(store_blob.data() + 8);
    if (count == 0)
        return;
    store_blob.resize(store_blob.size() - 4); // the CRC
    const std::vector<uint8_t> last(store_blob.end() - kStoreEntrySize, store_blob.end());
    store_blob.insert(store_blob.end(), last.begin(), last.end());
    choc::memory::writeLittleEndian(store_blob.data() + 8, count + 1);
    append_u32(store_blob, crc32(store_blob));
}

bool store_marked_newer(std::span<const uint8_t> store_blob) {
    if (store_blob.size() < 12 + 2 * kStoreEntrySize + 4 || // header, entries, CRC
        !has_magic(store_blob, kStateStoreMagic))
        return false;
    const auto last = store_blob.last(kStoreEntrySize + 4).first(kStoreEntrySize);
    const auto before = store_blob.last(2 * kStoreEntrySize + 4).first(kStoreEntrySize);
    return std::equal(last.begin(), last.end(), before.begin());
}

/// Null when the author's code threw, which an empty payload does not mean.
std::shared_ptr<const std::vector<uint8_t>>
try_serialize_plugin_state(const Processor& processor) noexcept {
    PULP_TRY {
        return std::make_shared<const std::vector<uint8_t>>(processor.serialize_plugin_state());
    }
    PULP_CATCH_ALL {
        return nullptr;
    }
}

/// plugin_state_payload(), but null when the author's code threw.
std::shared_ptr<const std::vector<uint8_t>> try_plugin_state_payload(const Processor& processor) {
    if (auto published = processor.published_plugin_state_snapshot())
        return published;
    return try_serialize_plugin_state(processor);
}

bool safe_deserialize_plugin_state(Processor& processor,
                                   std::span<const uint8_t> bytes) noexcept {
    PULP_TRY {
        return processor.deserialize_plugin_state(bytes);
    } PULP_CATCH_ALL {
        return false;
    }
}

struct EnvelopeSizes {
    uint32_t store_size = 0;
    uint32_t plugin_size = 0;
    std::size_t payload_size = 0;
    std::size_t expected_size = 0;
    std::size_t crc_offset = 0;
};

bool read_envelope_sizes(std::span<const uint8_t> bytes,
                         EnvelopeSizes& sizes) noexcept {
    if (bytes.size() < (kEnvelopeHeaderSize + kEnvelopeFooterSize)) {
        return false;
    }

    sizes.store_size = choc::memory::readLittleEndian<uint32_t>(bytes.data() + 8);
    sizes.plugin_size = choc::memory::readLittleEndian<uint32_t>(bytes.data() + 12);

    const auto max_size = std::numeric_limits<std::size_t>::max();
    const auto store_size = static_cast<std::size_t>(sizes.store_size);
    const auto plugin_size = static_cast<std::size_t>(sizes.plugin_size);
    if (plugin_size > max_size - store_size) {
        return false;
    }

    sizes.payload_size = store_size + plugin_size;
    const auto available_payload = bytes.size() - kEnvelopeHeaderSize - kEnvelopeFooterSize;
    if (sizes.payload_size > available_payload) {
        return false;
    }

    if (sizes.payload_size > max_size - kEnvelopeHeaderSize - kEnvelopeFooterSize) {
        return false;
    }
    sizes.expected_size = kEnvelopeHeaderSize + sizes.payload_size + kEnvelopeFooterSize;
    if (bytes.size() != sizes.expected_size) {
        return false;
    }

    sizes.crc_offset = kEnvelopeHeaderSize + sizes.payload_size;
    return true;
}

struct EnvelopeMigrationEntry {
    uint32_t from_version = 0;
    uint32_t to_version = 0;
    EnvelopeMigrationFn migration;
};

std::vector<EnvelopeMigrationEntry>& envelope_migrations() {
    static std::vector<EnvelopeMigrationEntry> migrations;
    return migrations;
}

std::mutex& envelope_migrations_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::optional<EnvelopeMigrationEntry> find_envelope_migration(uint32_t from_version) {
    std::lock_guard<std::mutex> lock(envelope_migrations_mutex());
    for (const auto& entry : envelope_migrations()) {
        if (entry.from_version == from_version) {
            return entry;
        }
    }
    return std::nullopt;
}

std::optional<uint32_t> find_envelope_migration_target(uint32_t from_version) noexcept {
    PULP_TRY {
        std::lock_guard<std::mutex> lock(envelope_migrations_mutex());
        for (const auto& entry : envelope_migrations()) {
            if (entry.from_version == from_version) {
                return entry.to_version;
            }
        }
    } PULP_CATCH_ALL {
        return std::nullopt;
    }
    return std::nullopt;
}

bool envelope_migration_chain_available(uint32_t from_version) noexcept {
    auto version = from_version;
    while (version < kEnvelopeVersion) {
        auto to_version = find_envelope_migration_target(version);
        if (!to_version.has_value() ||
            *to_version <= version ||
            *to_version > kEnvelopeVersion) {
            return false;
        }
        version = *to_version;
    }
    return version == kEnvelopeVersion;
}

std::optional<uint32_t> envelope_version(std::span<const uint8_t> bytes) {
    if (!has_magic(bytes, kEnvelopeMagic)
        || bytes.size() < (kEnvelopeHeaderSize + kEnvelopeFooterSize)) {
        return std::nullopt;
    }
    return choc::memory::readLittleEndian<uint32_t>(bytes.data() + 4);
}

bool has_valid_envelope_crc(std::span<const uint8_t> bytes) {
    if (!has_magic(bytes, kEnvelopeMagic)) {
        return false;
    }

    EnvelopeSizes sizes;
    if (!read_envelope_sizes(bytes, sizes)) {
        return false;
    }

    const uint32_t stored_crc =
        choc::memory::readLittleEndian<uint32_t>(bytes.data() + sizes.crc_offset);
    const uint32_t computed_crc = crc32_simple(bytes.data(), sizes.crc_offset);
    return stored_crc == computed_crc;
}

bool migrate_envelope_to_current(std::span<const uint8_t> bytes,
                                 std::vector<uint8_t>& migrated_storage) {
    auto version = envelope_version(bytes);
    if (!version.has_value() || *version > kEnvelopeVersion) {
        return false;
    }
    if (!has_valid_envelope_crc(bytes)) {
        return false;
    }
    if (*version == kEnvelopeVersion) {
        migrated_storage.assign(bytes.begin(), bytes.end());
        return true;
    }

    std::vector<uint8_t> current(bytes.begin(), bytes.end());
    while (*version != kEnvelopeVersion) {
        auto migration = find_envelope_migration(*version);
        if (!migration.has_value()
            || migration->to_version <= *version
            || migration->to_version > kEnvelopeVersion) {
            return false;
        }

        std::vector<uint8_t> next;
        if (!migration->migration(current, next) || next.empty()) {
            return false;
        }

        auto next_version = envelope_version(next);
        if (!next_version.has_value() || *next_version != migration->to_version) {
            return false;
        }

        current = std::move(next);
        version = next_version;
    }

    migrated_storage = std::move(current);
    return true;
}

bool parse_blob(std::span<const uint8_t> bytes,
                ParsedBlob& parsed,
                std::vector<uint8_t>& migrated_storage) {
    if (has_magic(bytes, kStateStoreMagic)) {
        parsed.store_blob = bytes;
        parsed.plugin_blob = {};
        return true;
    }

    if (!has_magic(bytes, kEnvelopeMagic)) {
        return false;
    }

    if (bytes.size() < (kEnvelopeHeaderSize + kEnvelopeFooterSize)) {
        return false;
    }

    const uint32_t version =
        choc::memory::readLittleEndian<uint32_t>(bytes.data() + 4);
    if (version > kEnvelopeVersion) {
        return false;
    }
    if (version < kEnvelopeVersion) {
        if (!migrate_envelope_to_current(bytes, migrated_storage)) {
            return false;
        }
        bytes = migrated_storage;
    }

    const uint32_t readable_version =
        choc::memory::readLittleEndian<uint32_t>(bytes.data() + 4);
    if (readable_version != kEnvelopeVersion) {
        return false;
    }

    EnvelopeSizes sizes;
    if (!read_envelope_sizes(bytes, sizes)) {
        return false;
    }

    const uint32_t stored_crc =
        choc::memory::readLittleEndian<uint32_t>(bytes.data() + sizes.crc_offset);
    const uint32_t computed_crc = crc32_simple(bytes.data(), sizes.crc_offset);
    if (stored_crc != computed_crc) {
        return false;
    }

    parsed.store_blob = bytes.subspan(kEnvelopeHeaderSize, sizes.store_size);
    parsed.plugin_blob = bytes.subspan(kEnvelopeHeaderSize + sizes.store_size,
                                       sizes.plugin_size);
    parsed.store_is_newer = store_marked_newer(parsed.store_blob);
    return true;
}

bool restore_previous_state(const std::vector<uint8_t>& store_blob,
                            const std::vector<uint8_t>* plugin_blob, state::StateStore& store,
                            Processor& processor) {
    const bool store_restored = store.deserialize(store_blob);
    PULP_ASSERT(store_restored, "StateStore rollback must succeed");
    if (!store_restored) {
        return false;
    }

    // The processor could not say what it held. An empty payload would mean
    // "reset to defaults" and wipe it, so leave the processor as it is.
    if (!plugin_blob)
        return false;

    const bool plugin_restored = safe_deserialize_plugin_state(processor, *plugin_blob);
    // Author restore code may reject or throw for both the requested payload
    // and the rollback payload. Never turn that into a host-process abort; the
    // StateStore has still been restored and the adapter reports failure.
    return plugin_restored;
}

} // namespace

uint32_t crc32(std::span<const uint8_t> bytes) noexcept {
    const auto& t = kCrc32Tables.t;
    auto load = [](const uint8_t* p) { return choc::memory::readLittleEndian<uint32_t>(p); };
    uint32_t crc = 0xFFFFFFFFu;
    const uint8_t* p = bytes.data();
    std::size_t len = bytes.size();
    while (len >= 8) {
        const uint32_t a = load(p) ^ crc;
        const uint32_t b = load(p + 4);
        crc = t[7][a & 0xFFu] ^ t[6][(a >> 8) & 0xFFu] ^ t[5][(a >> 16) & 0xFFu] ^ t[4][a >> 24] ^
              t[3][b & 0xFFu] ^ t[2][(b >> 8) & 0xFFu] ^ t[1][(b >> 16) & 0xFFu] ^ t[0][b >> 24];
        p += 8;
        len -= 8;
    }
    while (len-- > 0)
        crc = t[0][(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

uint32_t current_envelope_version() {
    return kEnvelopeVersion;
}

const char* restore_diagnostic_status_name(RestoreDiagnosticStatus status) noexcept {
    switch (status) {
        case RestoreDiagnosticStatus::ok: return "ok";
        case RestoreDiagnosticStatus::empty_blob: return "empty_blob";
        case RestoreDiagnosticStatus::unknown_format: return "unknown_format";
        case RestoreDiagnosticStatus::truncated_envelope: return "truncated_envelope";
        case RestoreDiagnosticStatus::unsupported_envelope_version: return "unsupported_envelope_version";
        case RestoreDiagnosticStatus::envelope_migration_unavailable: return "envelope_migration_unavailable";
        case RestoreDiagnosticStatus::payload_size_mismatch: return "payload_size_mismatch";
        case RestoreDiagnosticStatus::crc_mismatch: return "crc_mismatch";
        case RestoreDiagnosticStatus::empty_store_payload: return "empty_store_payload";
        case RestoreDiagnosticStatus::total_size_budget_exceeded: return "total_size_budget_exceeded";
        case RestoreDiagnosticStatus::store_size_budget_exceeded: return "store_size_budget_exceeded";
        case RestoreDiagnosticStatus::plugin_size_budget_exceeded: return "plugin_size_budget_exceeded";
    }
    return "unknown";
}

RestoreDiagnostics inspect_restore_blob(
    std::span<const uint8_t> bytes,
    const RestoreDiagnosticPolicy& policy) noexcept {
    RestoreDiagnostics diagnostics;
    diagnostics.total_bytes = static_cast<uint64_t>(bytes.size());
    diagnostics.large_state = policy.large_state_threshold_bytes > 0 &&
        diagnostics.total_bytes > policy.large_state_threshold_bytes;

    if (bytes.empty()) {
        diagnostics.status = RestoreDiagnosticStatus::empty_blob;
        return diagnostics;
    }
    if (policy.max_total_bytes > 0 && diagnostics.total_bytes > policy.max_total_bytes) {
        diagnostics.status = RestoreDiagnosticStatus::total_size_budget_exceeded;
        return diagnostics;
    }

    auto apply_budget = [&]() noexcept {
        if (policy.max_total_bytes > 0 && diagnostics.total_bytes > policy.max_total_bytes) {
            diagnostics.status = RestoreDiagnosticStatus::total_size_budget_exceeded;
            return;
        }
        if (policy.max_store_bytes > 0 && diagnostics.store_bytes > policy.max_store_bytes) {
            diagnostics.status = RestoreDiagnosticStatus::store_size_budget_exceeded;
            return;
        }
        if (policy.max_plugin_bytes > 0 && diagnostics.plugin_bytes > policy.max_plugin_bytes) {
            diagnostics.status = RestoreDiagnosticStatus::plugin_size_budget_exceeded;
            return;
        }
        diagnostics.status = RestoreDiagnosticStatus::ok;
    };

    if (has_magic(bytes, kStateStoreMagic)) {
        diagnostics.format = RestoreBlobFormat::legacy_state_store;
        diagnostics.store_bytes = diagnostics.total_bytes;
        apply_budget();
        return diagnostics;
    }

    if (!has_magic(bytes, kEnvelopeMagic)) {
        diagnostics.status = RestoreDiagnosticStatus::unknown_format;
        return diagnostics;
    }

    diagnostics.format = RestoreBlobFormat::envelope;
    if (bytes.size() < (kEnvelopeHeaderSize + kEnvelopeFooterSize)) {
        diagnostics.status = RestoreDiagnosticStatus::truncated_envelope;
        return diagnostics;
    }

    diagnostics.envelope_version = choc::memory::readLittleEndian<uint32_t>(bytes.data() + 4);
    diagnostics.requires_envelope_migration = diagnostics.envelope_version < kEnvelopeVersion;
    if (diagnostics.envelope_version > kEnvelopeVersion) {
        diagnostics.status = RestoreDiagnosticStatus::unsupported_envelope_version;
        return diagnostics;
    }

    EnvelopeSizes sizes;
    if (!read_envelope_sizes(bytes, sizes)) {
        diagnostics.status = RestoreDiagnosticStatus::payload_size_mismatch;
        return diagnostics;
    }

    diagnostics.store_bytes = sizes.store_size;
    diagnostics.plugin_bytes = sizes.plugin_size;
    diagnostics.requires_plugin_restore = sizes.plugin_size > 0;
    diagnostics.may_require_resource_relink = sizes.plugin_size > 0;

    const uint32_t stored_crc =
        choc::memory::readLittleEndian<uint32_t>(bytes.data() + sizes.crc_offset);
    const uint32_t computed_crc = crc32_simple(bytes.data(), sizes.crc_offset);
    if (stored_crc != computed_crc) {
        diagnostics.status = RestoreDiagnosticStatus::crc_mismatch;
        return diagnostics;
    }

    if (diagnostics.store_bytes == 0) {
        diagnostics.status = RestoreDiagnosticStatus::empty_store_payload;
        return diagnostics;
    }

    if (diagnostics.requires_envelope_migration &&
        !envelope_migration_chain_available(diagnostics.envelope_version)) {
        diagnostics.status = RestoreDiagnosticStatus::envelope_migration_unavailable;
        return diagnostics;
    }

    apply_budget();
    return diagnostics;
}

bool register_envelope_migration(uint32_t from_version,
                                 uint32_t to_version,
                                 EnvelopeMigrationFn migration) {
    if (from_version >= to_version
        || to_version > kEnvelopeVersion
        || !migration) {
        return false;
    }

    std::lock_guard<std::mutex> lock(envelope_migrations_mutex());
    for (const auto& entry : envelope_migrations()) {
        if (entry.from_version == from_version) {
            return false;
        }
    }

    envelope_migrations().push_back({from_version, to_version, std::move(migration)});
    return true;
}

std::vector<uint8_t> serialize(const state::StateStore& store,
                               const Processor& processor) {
    return serialize(store, processor, StoreLayout::full);
}

namespace {

std::vector<uint8_t> wrap_state(const state::StateStore& store, const Processor& processor,
                                StoreLayout layout, const std::vector<uint8_t>& plugin_blob,
                                bool store_is_newer = false) {
    std::vector<uint8_t> store_blob;
    if (layout == StoreLayout::processor_owned_when_declared && !plugin_blob.empty() &&
        processor.plugin_state_carries_parameters()) {
        // A store with no parameters but the same schema version: valid for any
        // release's StateStore::deserialize(), which then changes nothing.
        state::StateStore empty;
        empty.set_state_version(store.state_version());
        store_blob = empty.serialize();
    } else {
        store_blob = store.serialize();
    }
    if (plugin_blob.empty()) {
        return store_blob;
    }
    if (store_is_newer)
        mark_store_newer(store_blob);

    const std::size_t limit = detail::max_section_bytes.load(std::memory_order_relaxed);
    if (store_blob.size() > limit || plugin_blob.size() > limit) {
        return {};
    }

    std::vector<uint8_t> out;
    out.reserve(kEnvelopeHeaderSize + store_blob.size()
                + plugin_blob.size() + kEnvelopeFooterSize);

    out.insert(out.end(), kEnvelopeMagic, kEnvelopeMagic + 4);
    append_u32(out, kEnvelopeVersion);
    append_u32(out, static_cast<uint32_t>(store_blob.size()));
    append_u32(out, static_cast<uint32_t>(plugin_blob.size()));
    out.insert(out.end(), store_blob.begin(), store_blob.end());
    out.insert(out.end(), plugin_blob.begin(), plugin_blob.end());
    append_u32(out, crc32_simple(out.data(), out.size()));
    return out;
}

} // namespace

std::vector<uint8_t> serialize(const state::StateStore& store, const Processor& processor,
                               StoreLayout layout) {
    return wrap_state(store, processor, layout, *plugin_state_payload(processor));
}

std::shared_ptr<const std::vector<uint8_t>> plugin_state_payload(const Processor& processor) {
    if (auto payload = try_plugin_state_payload(processor))
        return payload;
    return std::make_shared<const std::vector<uint8_t>>();
}

namespace {

/// A payload may set parameters. When the store is newer than the payload, the
/// store is applied again after it, whatever the processor declares.
bool restore_parts(std::span<const uint8_t> store_blob, std::span<const uint8_t> plugin_blob,
                   bool store_is_newer, state::StateStore& store, Processor& processor) {
    state::StateStore probe;
    clone_schema(store, probe);
    if (!probe.deserialize(store_blob)) {
        return false;
    }

    const auto previous_store_blob = store.serialize();
    const auto previous_plugin_blob = try_serialize_plugin_state(processor);

    if (!store.deserialize(store_blob)) {
        restore_previous_state(previous_store_blob, previous_plugin_blob.get(), store, processor);
        return false;
    }

    if (safe_deserialize_plugin_state(processor, plugin_blob) &&
        (!store_is_newer || store.deserialize(store_blob))) {
        return true;
    }

    restore_previous_state(previous_store_blob, previous_plugin_blob.get(), store, processor);
    return false;
}

} // namespace

bool deserialize_parts(std::span<const uint8_t> store_blob, std::span<const uint8_t> plugin_blob,
                       state::StateStore& store, Processor& processor) {
    return restore_parts(store_blob, plugin_blob, false, store, processor);
}

bool deserialize(std::span<const uint8_t> bytes, state::StateStore& store, Processor& processor) {
    ParsedBlob parsed{};
    std::vector<uint8_t> migrated_storage;
    if (!parse_blob(bytes, parsed, migrated_storage)) {
        return false;
    }
    return restore_parts(parsed.store_blob, parsed.plugin_blob, parsed.store_is_newer, store,
                         processor);
}

namespace {
void log_given_up() {
    runtime::log_warn("State: the plug-in has changed since it refused its saved state, "
                      "so that state is no longer kept");
}
} // namespace

std::shared_ptr<const StateKeeper::Snapshot> StateKeeper::capture(const state::StateStore& store,
                                                                  const Processor& processor) {
    return std::make_shared<const Snapshot>(
        Snapshot{store.serialize(), try_plugin_state_payload(processor)});
}

void StateKeeper::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    used_.store(false, std::memory_order_relaxed);
    baseline_.reset();
    provisional_baseline_.reset();
    refused_.reset();
    last_good_.reset();
    window_opened_ = false;
    refused_load_ = 0;
    dirty_pending_from_restore_ = false;
}

void StateKeeper::window_opening(const state::StateStore& store, const Processor& processor) {
    window_probing(store, processor);
    window_opened();
}

void StateKeeper::window_probing(const state::StateStore& store, const Processor& processor) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (baseline_ || provisional_baseline_ || used_.load(std::memory_order_relaxed))
            return;
    }
    auto now = capture(store, processor);
    std::lock_guard<std::mutex> lock(mutex_);
    if (!baseline_ && !provisional_baseline_)
        provisional_baseline_ = std::move(now);
}

void StateKeeper::window_opened() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!baseline_)
        baseline_ = std::move(provisional_baseline_);
    else
        provisional_baseline_.reset();
    window_opened_ = true;
}

void StateKeeper::window_probe_cancel() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    provisional_baseline_.reset();
}

void StateKeeper::change_reported(bool from_restore) {
    bool gave_up = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A report raised before the active restore has refused its bytes
        // belongs to that restore. Once this restore has recorded a refusal,
        // a later report is a real edit even before the Loading scope ends.
        if (loads_running_ != 0 && (!refused_ || refused_load_ != loads_begun_))
            return;
        if (from_restore && refused_ && dirty_pending_from_restore_ && processor_ &&
            !processor_->state_dirty_since_mark())
            dirty_pending_from_restore_ = false;
        else if (refused_)
            gave_up = forget_refused();
        else
            used_.store(true, std::memory_order_relaxed);
    }
    if (gave_up)
        log_given_up();
}

bool StateKeeper::edited_since_refusal(const Processor& processor) const {
    return processor.state_dirty_pending() &&
           (!dirty_pending_from_restore_ || processor.state_dirty_since_mark());
}

bool StateKeeper::forget_refused() {
    used_.store(true, std::memory_order_relaxed);
    baseline_.reset();
    provisional_baseline_.reset();
    refused_load_ = 0;
    dirty_pending_from_restore_ = false;
    return std::exchange(refused_, nullptr) != nullptr;
}

StateKeeper::Loading::Loading(StateKeeper& keeper, const state::StateStore& store,
                              const Processor& processor)
    : keeper_(keeper) {
    untouched_ = keeper.untouched(store, processor);
    std::lock_guard<std::mutex> lock(keeper.mutex_);
    holding_ = keeper.refused_ != nullptr;
    begun_ = ++keeper.loads_begun_;
    ++keeper.loads_running_;
    keeper.processor_ = &processor;
}

StateKeeper::Loading::~Loading() {
    std::lock_guard<std::mutex> lock(keeper_.mutex_);
    --keeper_.loads_running_;
}

bool StateKeeper::untouched(const state::StateStore& store, const Processor& processor,
                            std::shared_ptr<const Snapshot>* observed) {
    std::shared_ptr<const Snapshot> before;
    bool holding = false;
    bool gave_up = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        before = baseline_;
        holding = refused_ != nullptr;
        if (holding && edited_since_refusal(processor))
            gave_up = forget_refused();
    }
    if (gave_up) {
        log_given_up();
        return false;
    }
    if (!holding) {
        if (used_.load(std::memory_order_relaxed) || processor.state_dirty_pending())
            return false;
        for (const auto& param : store.all_params()) {
            if (store.get_value(param.id) != param.range.default_value)
                return false;
        }
    }
    if (!before)
        return true;

    const auto now = capture(store, processor);
    if (observed)
        *observed = now;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bool same_payload = !now->payload;
        if (now->payload && before->payload)
            same_payload = *now->payload == *before->payload;
        // Not known until now, and there is nothing in it that a refused state
        // could replace, unless the user emptied it.
        const bool first_known_empty =
            holding && now->payload && !before->payload && now->payload->empty() && !window_opened_;
        if (now->store == before->store && (same_payload || first_known_empty)) {
            // Without a payload, changes made in the window can no longer be
            // ruled out, so its own data must win once it can say what that is.
            if (((!now->payload && !holding) || first_known_empty) && baseline_ == before)
                baseline_ = now;
            return true;
        }
        if (baseline_ == before)
            gave_up = forget_refused();
    }
    if (gave_up)
        log_given_up();
    return false;
}

StateKeeper::Save StateKeeper::prepare_save(const state::StateStore& store,
                                            const Processor& processor) {
    Save out;
    bool gave_up = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // The adapter may not have delivered a pending dirty edge yet. Check
        // it before copying refused_ so a post-refusal edit cannot be saved
        // as the rejected bytes.
        if (refused_ && edited_since_refusal(processor))
            gave_up = forget_refused();
    }
    if (gave_up)
        log_given_up();
    std::uint64_t begun = 0;
    bool loading = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        out.refused = refused_;
        begun = loads_begun_;
        loading = loads_running_ != 0;
    }
    if (out.refused) {
        std::shared_ptr<const Snapshot> comparison;
        if (untouched(store, processor, &comparison))
            return out;
        out.refused.reset();
        if (comparison && comparison->payload)
            out.payload = comparison->payload;
    }

    if (!out.payload)
        out.payload = try_plugin_state_payload(processor);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (out.payload) {
            // Read beside a load, it can be of the state before it or half of
            // the new one.
            if (!loading && begun == loads_begun_)
                last_good_ = out.payload;
            return out;
        }
        out.payload = last_good_;
    }
    out.payload_is_older = true;
    if (out.payload) {
        runtime::log_warn("State: the plug-in failed to save its own data; "
                          "its last good data was saved with the current parameters");
    } else {
        runtime::log_warn("State: the plug-in failed to save its own data; "
                          "only its parameters were saved");
        out.payload = std::make_shared<const Bytes>();
    }
    return out;
}

std::vector<uint8_t> StateKeeper::save(const state::StateStore& store, const Processor& processor,
                                       StoreLayout layout) {
    const auto state = prepare_save(store, processor);
    if (state.refused)
        return state.refused->bytes;
    return wrap(state, store, processor, layout);
}

std::vector<uint8_t> StateKeeper::wrap(const Save& state, const state::StateStore& store,
                                       const Processor& processor, StoreLayout layout) {
    // An older payload does not carry the current parameters, so write them.
    if (state.payload_is_older && !state.payload->empty())
        return wrap_state(store, processor, StoreLayout::full, *state.payload, true);
    return wrap_state(store, processor, state.payload_is_older ? StoreLayout::full : layout,
                      *state.payload);
}

bool StateKeeper::load(std::span<const uint8_t> bytes, state::StateStore& store,
                       Processor& processor, const Loading& loading, int container) {
    ParsedBlob parsed{};
    std::vector<uint8_t> migrated_storage;
    if (parse_blob(bytes, parsed, migrated_storage) &&
        restore_parts(parsed.store_blob, parsed.plugin_blob, parsed.store_is_newer, store,
                      processor)) {
        accepted(parsed.plugin_blob);
        return true;
    }
    refused(bytes, store, processor, loading, container);
    return false;
}

void StateKeeper::accepted(std::span<const uint8_t> payload) {
    auto good = std::make_shared<const Bytes>(payload.begin(), payload.end());
    bool gave_up = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        gave_up = forget_refused();
        last_good_ = std::move(good);
    }
    if (gave_up)
        log_given_up();
}

void StateKeeper::accepted_without_payload() {
    bool gave_up = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        gave_up = forget_refused();
    }
    if (gave_up)
        log_given_up();
}

void StateKeeper::refused(std::span<const uint8_t> bytes, const state::StateStore& store,
                          Processor& processor, const Loading& loading, int container) {
    if (!loading.untouched_ || !loading.keep_ || bytes.empty())
        return;
    // The first block may have run since the load began. The adapter holds its
    // restore gate here, so none can start now.
    if (!loading.holding_ && used_.load(std::memory_order_relaxed))
        return;
    // Untouched before the load, so a waiting report is a restore's, not an edit.
    // Marked before the snapshot: a report raised beside it must count as an edit.
    processor.mark_state_dirty_seen();
    auto now = capture(store, processor);
    auto kept =
        std::make_shared<const Refused>(Refused{Bytes(bytes.begin(), bytes.end()), container});
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (baseline_ && !baseline_->payload)
            now = std::make_shared<const Snapshot>(Snapshot{now->store, nullptr});
        refused_ = std::move(kept);
        refused_load_ = loading.begun_;
        dirty_pending_from_restore_ = processor.state_dirty_pending();
        baseline_ = std::move(now);
    }
    runtime::log_warn("State: the plug-in could not read its saved state; "
                      "it is kept and saved unchanged until something changes");
}

} // namespace pulp::format::plugin_state_io
