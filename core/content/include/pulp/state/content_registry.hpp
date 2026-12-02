#pragma once

/// @file content_registry.hpp
/// Discovery for installed data-only Pulp content packs.

#include <pulp/state/content_capability_manifest.hpp>
#include <pulp/state/content_install_limits.hpp>
#include <pulp/state/preset_manager.hpp>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pulp::state {

/// Metadata for one installed content pack.
struct ContentPackInfo {
    std::string id;
    std::string name;
    std::string version;
    std::filesystem::path root;
    std::vector<std::string> kinds;
    std::vector<std::string> capabilities;
    std::vector<std::filesystem::path> presets;
    std::vector<std::filesystem::path> themes;
    std::vector<std::filesystem::path> samples;
    std::vector<std::filesystem::path> sample_banks;
    std::vector<std::filesystem::path> wavetables;
};

enum class ContentReloadPolicy { hot_reload, manual_rescan, restart_required };

struct ContentInstallPolicy {
    std::string kind;
    ContentReloadPolicy policy = ContentReloadPolicy::restart_required;
};

struct ContentInstallPreview {
    bool ok = false;
    ContentPackInfo pack;
    ContentCapabilityManifest plugin;
    std::filesystem::path source;
    std::filesystem::path install_root;
    std::vector<ContentInstallPolicy> policies;
    std::vector<std::string> issues;
};

struct ContentInstallResult {
    bool ok = false;
    ContentInstallPreview preview;
    std::vector<std::string> issues;
};

/// Installed content lookup. Content packs are data-only and live under the
/// same user-data root used by `pulp content install`.
class ContentRegistry {
  public:
    explicit ContentRegistry(std::filesystem::path data_root = platform_data_root());

    static std::filesystem::path platform_data_root();
    static std::filesystem::path content_root_for_data_root(const std::filesystem::path& data_root);

    const std::filesystem::path& data_root() const {
        return data_root_;
    }
    std::filesystem::path content_root() const;

    /// Return all installed packs for a plugin id, without capability filtering.
    std::vector<ContentPackInfo> packs_for_plugin(const std::string& plugin_id) const;

    /// Return installed packs whose capabilities/kinds match the plugin manifest.
    std::vector<ContentPackInfo> packs_for_plugin(const ContentCapabilityManifest& manifest) const;

    /// Return content-pack presets as read-only factory/expansion presets.
    std::vector<PresetInfo> presets_for_plugin(const ContentCapabilityManifest& manifest) const;

  private:
    std::filesystem::path data_root_;
};

/// A PresetManager content-preset source backed by this registry: it lists the
/// installed packs' presets under `data_root`, or under platform_data_root()
/// when `data_root` is empty. Install it on a PresetManager that opts into
/// content discovery (PresetManager::set_content_preset_source).
ContentPresetSource content_registry_preset_source();

/// Validate a local content-pack directory or .pulpcontent archive against a
/// trusted plugin runtime manifest without copying any files. This is the
/// runtime-side backend for in-app "Install Content Pack..." and drag/drop
/// review flows. An archive whose declared decompressed sizes exceed `limits`
/// is refused from its central directory, before any entry is inflated.
ContentInstallPreview preview_content_pack_install(
    const std::filesystem::path& input, const ContentCapabilityManifest& plugin,
    const std::filesystem::path& data_root = ContentRegistry::platform_data_root(),
    const ContentInstallLimits& limits = {});

/// Install a previously previewable data-only content pack. `approved` must be
/// true so UI code cannot accidentally turn preview/drop into mutation. The same
/// `limits` gate extraction as they gate the preview.
ContentInstallResult
install_content_pack(const std::filesystem::path& input, const ContentCapabilityManifest& plugin,
                     const std::filesystem::path& data_root = ContentRegistry::platform_data_root(),
                     bool approved = false, const ContentInstallLimits& limits = {});

const char* to_string(ContentReloadPolicy policy);

// Directory-pack copy, shared by `pulp content` and install_content_pack.
// A symlink anywhere in the pack is refused, and so is a regular file with
// more than one hard link: another name for it can sit outside the pack, and
// no path check can tell the two apart. On POSIX every source is opened
// relative to the pack root without following links, its type and link count
// are checked on the opened descriptor, and the bytes are read from that same
// descriptor, so a source swapped after the scan cannot admit unchecked bytes.

/// Options for copy_content_pack_files.
struct ContentCopyOptions {
    /// Called once after every source passed the scan and before the first
    /// byte is copied. Tests use it to change the pack between the two.
    std::function<void()> after_scan;
};

/// Copies `pulp.package.json` and every declared export path (a file, or a
/// directory copied recursively) from `source_root` into `dest_root`.
/// Returns false with `error` set when the pack holds a link, a source cannot
/// be read, or the destination cannot be written. A refusal during the copy
/// can leave a partial `dest_root`; callers discard it.
bool copy_content_pack_files(const std::filesystem::path& source_root,
                             const std::filesystem::path& dest_root,
                             const std::vector<std::string>& declared_paths, std::string& error,
                             const ContentCopyOptions& options = {});

} // namespace pulp::state
