#pragma once

/// @file preset_manager.hpp
/// Built-in preset management — save/load/delete/rename/import.
/// No more rolling your own PresetManager for every plugin.

#include <pulp/state/content_capability_manifest.hpp>
#include <pulp/state/store.hpp>
#include <string>
#include <vector>
#include <functional>
#include <filesystem>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>

namespace pulp::state {

/// Author-supplied descriptive metadata carried by a preset file (schema 2).
/// Distinct from the parameter payload; absent fields stay empty.
struct PresetMetadata {
    std::string author;
    std::string description;
    std::vector<std::string> tags;
    /// Optional author hint for default program ordering; negative or absent
    /// means "no hint".
    std::optional<int> program;
};

/// A preset parsed and validated off the audio thread, ready to apply.
///
/// `PresetManager::prepare()` does all file IO, parsing, name resolution and
/// range clamping; applying the result is a plain batch of parameter writes.
/// Values are clamped to each parameter's range at prepare time, so
/// `apply_rt()` can hand them to the real-time batch write unchanged.
struct PreparedPreset {
    std::string name;           ///< File stem
    std::filesystem::path path; ///< Source file
    int schema = 1;             ///< 1 = legacy file, 2 = schema 2
    PresetMetadata metadata;
    std::vector<StateStore::ParamWrite> writes;
    /// Names present in the file that match no registered parameter.
    /// Only populated when the file parsed as strict JSON.
    std::vector<std::string> unknown_params;
    /// Registered parameters the file did not mention; they keep their value.
    std::vector<std::string> missing_params;

    /// Apply as one real-time-safe batch (see StateStore::set_values_rt).
    /// Main-thread listeners are queued until StateStore::pump_listeners().
    void apply_rt(StateStore& store) const;
};

/// Metadata for a single preset file.
struct PresetInfo {
    std::string name;                  ///< Display name (filename without extension)
    std::filesystem::path path;        ///< Full path to the preset file
    bool is_factory = false;           ///< True if this is a bundled factory preset
    std::string folder;                ///< Relative folder path (empty for root)
    std::string author;                ///< Optional author name
    std::string description;           ///< Optional description
    std::vector<std::string> tags;     ///< Optional category tags
};

/// One parameter value read from a preset file.
struct ParamSetting {
    ParamID id = 0;
    float value = 0.0f;
};

/// Lists installed content-pack presets for a plugin's content manifest.
/// `data_root` is the explicit content data root, or empty for the platform
/// default.
using ContentPresetSource = std::function<std::vector<PresetInfo>(
    const ContentCapabilityManifest& manifest, const std::filesystem::path& data_root)>;

/// Built-in preset manager for Pulp plugins.
///
/// Handles the full preset lifecycle: save, load, delete, rename, import,
/// factory vs user separation, folder scanning, and current-preset tracking.
///
/// Preset files are JSON with the plugin's serialized state plus metadata.
///
/// Storage locations (platform-standard):
/// - macOS: ~/Library/Audio/Presets/<manufacturer>/<plugin_name>/
/// - Windows: %APPDATA%/<manufacturer>/<plugin_name>/Presets/
/// - Linux: ~/.config/<manufacturer>/<plugin_name>/presets/
///
/// Factory presets live in the plugin bundle's Resources/Presets/ directory.
///
/// @code
/// PresetManager presets(store, "MyCompany", "MyPlugin");
/// presets.save("Init");
/// presets.load(presets.user_presets()[0]);
/// @endcode
class PresetManager {
public:
    /// Construct with a StateStore and plugin identity for path resolution.
    PresetManager(StateStore& store, const std::string& manufacturer,
                  const std::string& plugin_name);

    // ── Save/Load ────────────────────────────────────────────────────────

    /// Save current state as a named preset in the user presets folder.
    /// @param name Preset name (used as filename, .json appended)
    /// @param folder Optional subfolder within user presets directory
    /// @return True on success. A name or folder that is not a single path
    ///   component (contains a separator, is "." or "..", or embeds NUL)
    ///   is rejected.
    bool save(const std::string& name, const std::string& folder = "");

    /// Save with author-supplied metadata (written as schema 2 fields).
    bool save(const std::string& name, const std::string& folder, const PresetMetadata& metadata);

    /// Load a preset from a PresetInfo (sets all parameter values).
    /// @return True on success.
    bool load(const PresetInfo& preset);

    /// Load a preset by file path.
    bool load(const std::filesystem::path& path);

    /// Parse and validate a preset file without touching the store. Returns
    /// nullopt when the file cannot be read or has no parameter object.
    /// Safe to call from any non-audio thread; allocates and reads disk.
    std::optional<PreparedPreset> prepare(const std::filesystem::path& path) const;

    /// Apply a prepared preset on the calling thread (per-parameter
    /// StateStore::set_value, so main-thread listeners fire immediately) and
    /// update current-preset tracking and `on_preset_loaded`.
    bool apply(const PreparedPreset& prepared);

    /// Number of preset files parsed for metadata since construction. A
    /// repeated listing of unchanged files must not increase it.
    std::size_t metadata_parse_count() const {
        return metadata_parse_count_;
    }
    /// Read the parameter values a preset file holds without applying them.
    /// Only parameters the store defines and the file names are returned, in
    /// store order. Returns nullopt when the file cannot be read or has no
    /// parameters section. Lets a caller cache a preset once and apply it later
    /// from a thread that must not touch the file system.
    std::optional<std::vector<ParamSetting>> read_values(const std::filesystem::path& path) const;

    /// Delete a user preset file. Factory presets cannot be deleted.
    bool delete_preset(const PresetInfo& preset);

    /// Rename a user preset. Factory presets cannot be renamed, and the new
    /// name must be a single path component (see save()).
    bool rename(const PresetInfo& preset, const std::string& new_name);

    /// Import a preset file from an external location into user presets.
    std::optional<PresetInfo> import_file(const std::filesystem::path& source);

    // ── Discovery ────────────────────────────────────────────────────────

    /// Get all presets (factory + user), sorted alphabetically.
    std::vector<PresetInfo> all_presets() const;

    /// Get factory presets only.
    std::vector<PresetInfo> factory_presets() const;

    /// Get user presets only.
    std::vector<PresetInfo> user_presets() const;

    /// Get installed content-pack presets matching this plugin's content
    /// capabilities. These are read-only expansion/factory presets. Empty
    /// until both a content plugin id and a content-preset source are set.
    std::vector<PresetInfo> content_presets() const;

    /// Install the reader that lists installed content-pack presets. This state
    /// layer carries no content-pack reader of its own; the content-pack layer
    /// provides one (content_registry_preset_source()). Code that opts this manager into
    /// content discovery installs it together with set_content_plugin_id() or
    /// set_content_manifest(); the format adapters do neither, so their
    /// managers list no content-pack presets and carry no content-pack link.
    void set_content_preset_source(ContentPresetSource source);

    /// Opt into installed content-pack discovery for this plugin id.
    void set_content_plugin_id(std::string plugin_id);

    /// Limit installed content packs to matching capabilities such as
    /// `content.presets.v1`.
    void set_content_capabilities(std::vector<std::string> capabilities);

    /// Override the content data root. Intended for tests and explicit
    /// sandboxing; normal plugins use the platform user-data root.
    void set_content_data_root(std::filesystem::path data_root);

    /// Opt into content discovery from a parsed `pulp.plugin-runtime.v1`
    /// manifest embedded in the plugin/app bundle.
    void set_content_manifest(const ContentCapabilityManifest& manifest);

    /// Rescan preset directories (call after external changes).
    void refresh();

    // ── Current preset tracking ──────────────────────────────────────────

    /// The currently loaded preset (empty if unsaved/modified).
    const std::string& current_preset_name() const { return current_name_; }
    void set_current_preset_name(const std::string& name) { current_name_ = name; }

    /// True if parameters have changed since the last load/save.
    bool has_unsaved_changes() const { return unsaved_changes_; }
    void mark_as_changed() { unsaved_changes_ = true; }
    void mark_as_saved() { unsaved_changes_ = false; }

    // ── Navigation ───────────────────────────────────────────────────────

    /// Load the next preset in the list. Wraps around.
    bool load_next();
    /// Load the previous preset in the list. Wraps around.
    bool load_previous();

    // ── Callbacks ────────────────────────────────────────────────────────

    /// Called after a preset is loaded.
    std::function<void(const PresetInfo&)> on_preset_loaded;

    /// Called after the preset list changes (save/delete/rename/import).
    std::function<void()> on_list_changed;

    // ── Paths ────────────────────────────────────────────────────────────

    /// The user presets directory.
    std::filesystem::path user_presets_dir() const { return user_dir_; }

    /// The factory presets directory (inside the plugin bundle).
    std::filesystem::path factory_presets_dir() const { return factory_dir_; }

    /// Point factory-preset discovery at a directory.
    ///
    /// The constructor cannot resolve this on its own: the folder that holds a
    /// plug-in's bundled presets is format- and platform-specific (a macOS
    /// bundle keeps them under `Contents/Resources/Presets`, a flat iOS
    /// app-extension bundle directly under `Presets`), and a headless host has
    /// no bundle at all. Until a caller sets it, `factory_presets()` scans an
    /// empty path and returns nothing — so a plug-in that ships factory presets
    /// must call this, normally from its format adapter.
    void set_factory_presets_dir(std::filesystem::path dir) {
        factory_dir_ = std::move(dir);
        cache_valid_ = false;
    }

  private:
    bool write_preset(const std::string& name, const std::string& folder,
                      const PresetMetadata& metadata);

    StateStore& store_;
    std::string manufacturer_;
    std::string plugin_name_;
    std::filesystem::path user_dir_;
    std::filesystem::path factory_dir_;
    std::filesystem::path content_data_root_;
    std::string content_plugin_id_;
    std::vector<std::string> content_capabilities_;
    std::vector<std::string> content_kinds_;
    ContentPresetSource content_source_;

    std::string current_name_;
    bool unsaved_changes_ = false;

    std::vector<PresetInfo> cached_presets_;
    bool cache_valid_ = false;

    struct MetadataCacheEntry {
        std::filesystem::file_time_type mtime{};
        std::uintmax_t size = 0;
        PresetMetadata metadata;
    };
    mutable std::unordered_map<std::string, MetadataCacheEntry> metadata_cache_;
    mutable std::size_t metadata_parse_count_ = 0;

    void scan_directory(const std::filesystem::path& dir, bool is_factory,
                        std::vector<PresetInfo>& out) const;
    void ensure_user_dir();
    static std::filesystem::path platform_presets_root();
};

} // namespace pulp::state
