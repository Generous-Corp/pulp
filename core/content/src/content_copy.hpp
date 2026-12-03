#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

// Directory-pack copy, shared by `pulp content` (tools/cli) and
// install_content_pack. Internal to Pulp, not installed: its callers include
// it by relative path so it adds no public header and pulls no state headers
// into their translation units.
//
// The copy covers `pulp.package.json` and the declared exports only. Among
// those paths a symlink is refused, and so is a regular file with more than
// one hard link: another name for it can sit outside the pack, and no path
// check can tell the two apart. On POSIX every source is opened relative to
// the pack root without following links, its type and link count are checked
// on the opened descriptor, and the bytes are read from that same descriptor,
// so a source swapped after the scan cannot admit unchecked bytes. On Windows
// the checks are by path and are best-effort against a concurrent writer.

namespace pulp::state {

/// Options for copy_content_pack_files.
struct ContentCopyOptions {
    /// Called once after every source passed the scan and before the first
    /// byte is copied. Tests use it to change the pack between the two.
    std::function<void()> after_scan;
};

/// Test seam: when set, every copy made without its own `after_scan` calls it
/// at that point (and the archive paths call it before extracting), so a test
/// can change a pack between validation and copy through the public install
/// entry points. Not thread-safe; tests only.
void set_content_copy_after_scan_for_testing(std::function<void()> hook);

/// Runs the test seam, if set. The archive install paths call it after the
/// snapshot was validated and before it is extracted.
void run_content_copy_after_scan_for_testing();

/// Test seam: runs after an install classified its input (directory or
/// archive) and before validation reads it. Not thread-safe; tests only.
void set_content_input_checked_hook_for_testing(std::function<void()> hook);
void run_content_input_checked_for_testing();

/// Test seam: makes the platform's atomic no-replace rename report `fault`
/// (an errno such as ENOSYS or EINVAL, as an unsupported kernel or filesystem
/// does); 0 restores the real call. Lets a test show publication fails closed.
void set_content_exclusive_rename_fault_for_testing(int fault);

/// Copies `pulp.package.json` and every declared export path (a file, or a
/// directory copied recursively) from `source_root` into `dest_root`.
/// Returns false with `error` set when the pack holds a link, a source cannot
/// be read, or the destination cannot be written. A refusal during the copy
/// can leave a partial `dest_root`; callers discard it.
bool copy_content_pack_files(const std::filesystem::path& source_root,
                             const std::filesystem::path& dest_root,
                             const std::vector<std::string>& declared_paths, std::string& error,
                             const ContentCopyOptions& options = {});

/// The reserved directory, directly under `Content/<plugin>/`, that holds
/// stages. Every inventory reader skips entries whose name starts with
/// `.pulp-content-`, and no plugin, package or version id may start with `.`.
inline constexpr const char* kContentStagingDirName = ".pulp-content-staging";

/// Whether a name is in the installer's reserved namespace (a stage or an
/// update backup) and must not be read, or accepted, as a plugin, package or
/// version id. Other names, a leading dot included, stay valid.
inline bool is_reserved_content_name(const std::string& name) {
    return name.rfind(".pulp-content-", 0) == 0;
}

/// Whether an entry of the Content tree is reserved for the installer.
inline bool is_reserved_content_entry(const std::filesystem::path& path) {
    return is_reserved_content_name(path.filename().string());
}

/// The output path an archive entry name extracts to, for spotting two
/// entries that would write the same file: normalised, `/`-separated, with no
/// trailing slash.
inline std::string archive_output_key(const std::string& name) {
    auto key = std::filesystem::path(name).lexically_normal().generic_string();
    while (!key.empty() && key.back() == '/')
        key.pop_back();
    return key;
}

/// Copies the regular file `source` (through one opened descriptor on POSIX)
/// to a new file `dest`, keeping its permission bits without setuid, setgid
/// or sticky. Used to take a private snapshot of an archive before it is
/// validated and extracted, so both read the same bytes.
bool snapshot_file(const std::filesystem::path& source, const std::filesystem::path& dest,
                   std::string& error);

/// A private directory a pack is staged in before it is published.
///
/// create() makes an exclusive `stage-XXXXXX` directory inside
/// `<plugin root>/.pulp-content-staging`. That directory is created 0700 and,
/// if it already exists, must be owned by this user with no group or other
/// write bit. Living under the plugin's Content directory puts the stage on
/// the destination's volume, so publication is one rename, and the reserved
/// name keeps it out of every inventory. The pack is assembled in pack_dir(),
/// which is created like any new directory so it takes the user's umask; an
/// archive snapshot can sit beside it at snapshot_path(). publish() moves
/// pack_dir() onto a destination that must not exist. The stage is removed
/// on destruction, and so is every directory create() or a failed publish()
/// made that is empty by then.
class ContentStage {
  public:
    ContentStage() = default;
    ContentStage(const ContentStage&) = delete;
    ContentStage& operator=(const ContentStage&) = delete;
    ~ContentStage();

    bool create(const std::filesystem::path& plugin_root, std::string& error);
    std::filesystem::path pack_dir() const;
    std::filesystem::path snapshot_path(const std::filesystem::path& source) const;
    /// Moves pack_dir() to `dest` by one atomic no-replace rename on the same
    /// volume (renamex_np RENAME_EXCL, or renameat2 RENAME_NOREPLACE). Where
    /// the filesystem has none it fails closed. Any failure is reported;
    /// nothing is copied into `dest` piecemeal.
    bool publish(const std::filesystem::path& dest, std::string& error);
    const std::filesystem::path& path() const {
        return stage_;
    }

  private:
    std::filesystem::path stage_;
    std::vector<std::filesystem::path> created_;
};

} // namespace pulp::state
