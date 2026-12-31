#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace pulp::state {
class StateStore;
}

namespace pulp::format {
class Processor;

namespace plugin_state_io {

using EnvelopeMigrationFn =
    std::function<bool(std::span<const uint8_t> source,
                       std::vector<uint8_t>& destination)>;

uint32_t current_envelope_version();

/// CRC-32 (IEEE 802.3, reflected, init and final xor 0xFFFFFFFF) used by the
/// host state envelope and the AU compact state. Table driven, eight bytes per
/// step; the value is identical to the bitwise definition.
[[nodiscard]] uint32_t crc32(std::span<const uint8_t> bytes) noexcept;

enum class RestoreBlobFormat : uint8_t {
    unknown,
    legacy_state_store,
    envelope,
};

enum class RestoreDiagnosticStatus : uint8_t {
    ok,
    empty_blob,
    unknown_format,
    truncated_envelope,
    unsupported_envelope_version,
    envelope_migration_unavailable,
    payload_size_mismatch,
    crc_mismatch,
    empty_store_payload,
    total_size_budget_exceeded,
    store_size_budget_exceeded,
    plugin_size_budget_exceeded,
};

[[nodiscard]] const char* restore_diagnostic_status_name(
    RestoreDiagnosticStatus status) noexcept;

struct RestoreDiagnosticPolicy {
    uint64_t max_total_bytes = 0;
    uint64_t max_store_bytes = 0;
    uint64_t max_plugin_bytes = 0;
    uint64_t large_state_threshold_bytes = 0;
};

struct RestoreDiagnostics {
    RestoreDiagnosticStatus status = RestoreDiagnosticStatus::unknown_format;
    RestoreBlobFormat format = RestoreBlobFormat::unknown;
    uint64_t total_bytes = 0;
    uint32_t envelope_version = 0;
    uint64_t store_bytes = 0;
    uint64_t plugin_bytes = 0;
    bool requires_envelope_migration = false;
    bool requires_plugin_restore = false;
    bool may_require_resource_relink = false;
    bool large_state = false;

    [[nodiscard]] bool ok() const noexcept { return status == RestoreDiagnosticStatus::ok; }
};

/// Inspect a host-facing plugin state blob without mutating live plugin state.
/// This performs structural validation, size-budget checks, and large-state /
/// plugin-payload signaling so callers can decide whether restore and resource
/// relink work should be dispatched asynchronously.
[[nodiscard]] RestoreDiagnostics inspect_restore_blob(
    std::span<const uint8_t> bytes,
    const RestoreDiagnosticPolicy& policy = {}) noexcept;

bool register_envelope_migration(uint32_t from_version,
                                 uint32_t to_version,
                                 EnvelopeMigrationFn migration);

/// Serialize the host-facing plugin state blob for a Processor.
///
/// StateStore remains the parameter-only inner payload. When the processor
/// exposes a non-empty plugin-owned blob, this helper wraps both payloads in
/// a versioned outer envelope. When the plugin-owned blob is empty, the
/// legacy raw StateStore blob is returned unchanged.
std::vector<uint8_t> serialize(const state::StateStore& store,
                               const Processor& processor);

/// How much of the parameter store a host state blob carries.
enum class StoreLayout : uint8_t {
    /// Every parameter's id and value (the layout serialize() always writes).
    full,
    /// Leave the parameters to the processor when it declares
    /// Processor::plugin_state_carries_parameters() and has a non-empty
    /// payload: the envelope then holds a parameter-free store blob. Any other
    /// processor gets the full store.
    processor_owned_when_declared,
};

/// serialize() with an explicit store layout. serialize(store, processor) is
/// StoreLayout::full. The result always loads through deserialize(), and a
/// parameter-free store blob is also valid for releases that predate the layout.
/// Empty when a section is too large for the envelope's 32-bit lengths.
std::vector<uint8_t> serialize(const state::StateStore& store, const Processor& processor,
                               StoreLayout layout);

/// Restore a host-facing plugin state blob.
///
/// Accepts both legacy raw StateStore blobs and the combined envelope emitted
/// by serialize(). On failure, the live StateStore is rolled back to its
/// previous state before returning false.
bool deserialize(std::span<const uint8_t> bytes,
                 state::StateStore& store,
                 Processor& processor);

/// The processor-owned payload a host blob carries: the published snapshot when
/// the processor has one, else a fresh serialize_plugin_state(). Never null; an
/// empty vector means the processor has no payload of its own. A published
/// snapshot is shared, not copied.
std::shared_ptr<const std::vector<uint8_t>> plugin_state_payload(const Processor& processor);

/// Restore from an already-split parameter payload and plugin payload.
///
/// @p store_blob is a StateStore::serialize() blob. This is the second half of
/// deserialize(): the same schema probe, listener-silent restore, and rollback
/// of both layers when either is rejected. Adapters that carry the two payloads
/// in their own container call this instead of re-wrapping them in an envelope.
bool deserialize_parts(std::span<const uint8_t> store_blob, std::span<const uint8_t> plugin_blob,
                       state::StateStore& store, Processor& processor);

namespace detail {
/// Most bytes the store or the payload may take in an envelope. Tests lower it.
inline std::atomic<uint32_t> max_section_bytes{UINT32_MAX};
} // namespace detail

/// Keeps a plug-in instance's saved work from being replaced by less than it
/// was. The VST3 and CLAP adapters each own one in this split.
///
/// - A save whose serialize_plugin_state() throws writes the payload last saved
///   or last restored beside the current parameters. A payload read while a load
///   runs never counts. Without one, the parameters are saved alone.
/// - A state refused by an instance nothing has happened to yet is written back
///   unchanged by the next save, until a save or load finds a parameter or the
///   payload different. "Nothing has happened" means: no block rendered, no
///   state loaded, every parameter at its default, no change reported, and
///   nothing changed since a window was opened. While the processor cannot say
///   what its payload is, only the parameters are compared; if it never could,
///   any data of its own wins as soon as it can.
/// - A second refused state takes the place of the first.
///
/// "When a save or a load fails" in docs/guides/formats.md has the full rules.
///
/// It costs a plug-in nothing until a load is refused or a window opens before
/// the first block and load. No lock is held while the processor runs.
class StateKeeper {
  public:
    using Bytes = std::vector<uint8_t>;

    /// A refused state, and the adapter's own note of the container it came in.
    struct Refused {
        Bytes bytes;
        int container = 0;
    };

    /// What a save writes: `refused` as it is when set, else `payload`, which
    /// is never null then.
    struct Save {
        std::shared_ptr<const Refused> refused;
        std::shared_ptr<const Bytes> payload;
        bool payload_is_older = false; ///< serialize_plugin_state() threw
    };

    /// One restore, from before anything of it is applied until its result has
    /// been handed to load(), accepted() or refused(). Hold it that long.
    class [[nodiscard]] Loading {
      public:
        Loading(StateKeeper& keeper, const state::StateStore& store, const Processor& processor);
        Loading(const Loading&) = delete;
        Loading& operator=(const Loading&) = delete;
        ~Loading();

        /// Nothing had happened to the instance, or nothing since it refused a
        /// state.
        bool was_untouched() const noexcept {
            return untouched_;
        }
        /// These bytes are not whole, so a refusal must not keep them.
        void do_not_keep() noexcept {
            keep_ = false;
        }

      private:
        friend class StateKeeper;
        StateKeeper& keeper_;
        bool untouched_ = false;
        bool holding_ = false; ///< the keeper already held a refused state
        bool keep_ = true;
        std::uint64_t begun_ = 0;
    };

    /// Forget everything; the processor was just built.
    void start();

    /// A block is about to run. Audio-thread-safe.
    void rendering() noexcept {
        if (!used_.load(std::memory_order_relaxed))
            used_.store(true, std::memory_order_relaxed);
    }

    /// A window is about to open, through which the user can change anything.
    void window_opening(const state::StateStore& store, const Processor& processor);
    /// Capture the pre-creation baseline. Call window_opened() only when the
    /// editor was actually created; failed probes must not count as a window.
    void window_probing(const state::StateStore& store, const Processor& processor);
    void window_opened() noexcept;
    void window_probe_cancel() noexcept;

    /// The adapter took a raised Processor::flag_state_dirty(). Main thread.
    void change_reported(bool from_restore = false);

    [[nodiscard]] Save prepare_save(const state::StateStore& store, const Processor& processor);

    /// The envelope for @p state, which prepare_save() returned and refused
    /// nothing. It says when the parameters are newer than the payload.
    static std::vector<uint8_t> wrap(const Save& state, const state::StateStore& store,
                                     const Processor& processor,
                                     StoreLayout layout = StoreLayout::full);

    /// serialize() and deserialize() with the rules above. An empty save() has
    /// failed: tell the host, so that it keeps what it has.
    std::vector<uint8_t> save(const state::StateStore& store, const Processor& processor,
                              StoreLayout layout = StoreLayout::full);
    bool load(std::span<const uint8_t> bytes, state::StateStore& store, Processor& processor,
              const Loading& loading, int container = 0);

    /// For adapters that read their own container and call deserialize_parts().
    void accepted(std::span<const uint8_t> payload);
    /// Accept a container state that carries no processor payload. This clears
    /// a previously refused state and marks the instance used while preserving
    /// the last good payload for a later save fallback.
    void accepted_without_payload();
    void refused(std::span<const uint8_t> bytes, const state::StateStore& store,
                 Processor& processor, const Loading& loading, int container = 0);

  private:
    struct Snapshot {
        Bytes store;
        std::shared_ptr<const Bytes> payload; ///< null: the processor could not say
    };
    static std::shared_ptr<const Snapshot> capture(const state::StateStore& store,
                                                   const Processor& processor);

    bool untouched(const state::StateStore& store, const Processor& processor,
                   std::shared_ptr<const Snapshot>* observed = nullptr);
    /// A report is waiting that the refused restore did not raise. Under mutex_.
    bool edited_since_refusal(const Processor& processor) const;
    /// Drop baseline and refused state. @return true when there was one.
    bool forget_refused();

    std::atomic<bool> used_{false};
    std::mutex mutex_;
    /// What an untouched instance looks like, once there is a reason to know.
    std::shared_ptr<const Snapshot> baseline_;
    std::shared_ptr<const Snapshot> provisional_baseline_;
    std::shared_ptr<const Refused> refused_;
    std::shared_ptr<const Bytes> last_good_;
    bool window_opened_ = false; ///< ever, so the user may have cleared something
    int loads_running_ = 0;
    std::uint64_t loads_begun_ = 0;
    std::uint64_t refused_load_ = 0;
    bool dirty_pending_from_restore_ = false;
    const Processor* processor_ = nullptr;
};

/// One attempt to open an editor: counts as a window only once opened() is
/// called, so an editor that fails to open leaves the keeper as it was. A null
/// keeper does nothing.
class WindowAttempt {
  public:
    WindowAttempt(StateKeeper* keeper, const state::StateStore& store, const Processor& processor)
        : keeper_(keeper) {
        if (keeper_)
            keeper_->window_probing(store, processor);
    }
    WindowAttempt(const WindowAttempt&) = delete;
    WindowAttempt& operator=(const WindowAttempt&) = delete;
    ~WindowAttempt() {
        if (keeper_)
            keeper_->window_probe_cancel();
    }
    void opened() noexcept {
        if (keeper_)
            keeper_->window_opened();
        keeper_ = nullptr;
    }

  private:
    StateKeeper* keeper_;
};

} // namespace plugin_state_io
} // namespace pulp::format
