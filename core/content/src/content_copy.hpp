#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <set>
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

/// Test seam: runs each time the installer's internal preview starts reading an
/// input (a manifest, an archive or a staged copy), so a test can show that a
/// refusal returned without reading or extracting anything. Not thread-safe;
/// tests only.
void set_content_preview_read_hook_for_testing(std::function<void()> hook);
void run_content_preview_read_for_testing();

/// Test seam: makes install_content_pack's index write fail after it has
/// published the pack, so a test can show the rollback leaves the data root as
/// it was. Not thread-safe; tests only.
void set_content_index_write_fault_for_testing(bool fault);
bool content_index_write_fault_for_testing();

/// Test seam: makes the platform's atomic no-replace rename report `fault`
/// (an errno such as ENOSYS or EINVAL, as an unsupported kernel or filesystem
/// does); 0 restores the real call. Lets a test show publication fails closed.
void set_content_exclusive_rename_fault_for_testing(int fault);

/// Whether `path` names a content archive by its extension.
inline bool is_archive_name(const std::filesystem::path& path) {
    const auto ext = path.extension();
    return ext == ".pulpcontent" || ext == ".zip";
}

/// Reads the declared export paths from the manifest staged at
/// `staged_manifest`. Each side passes its own manifest parser.
using DeclaredExports = std::function<bool(const std::filesystem::path& staged_manifest,
                                           std::vector<std::string>& declared, std::string& error)>;

/// An install's input, opened once and classified by what was opened.
///
/// open() resolves the path once and opens it without following a link. The
/// kind comes from the opened file (a directory, or a regular file with an
/// archive extension), not from the name, and every later read goes through
/// that one descriptor: the pathname is never consulted again, so a path
/// replaced after open() (a directory swapped for an archive, or a pack root
/// swapped for another) changes nothing an install reads. A missing path is
/// `missing`, anything else `other`; validation refuses both. On Windows the
/// reads are by the resolved path and are best-effort against a concurrent
/// writer.
class ContentSource {
  public:
    enum class Kind { missing, directory, archive, other };

    ContentSource() = default;
    ContentSource(const ContentSource&) = delete;
    ContentSource& operator=(const ContentSource&) = delete;
    ~ContentSource();

    /// False only when the path exists and cannot be opened.
    bool open(const std::filesystem::path& input, std::string& error);
    Kind kind() const {
        return kind_;
    }
    /// The path as the caller gave it.
    const std::filesystem::path& input() const {
        return input_;
    }
    /// Copies an archive's bytes from the opened file to a new file `dest`.
    bool snapshot_to(const std::filesystem::path& dest, std::string& error) const;
    /// Copies a directory pack's `pulp.package.json`, then every export
    /// `declared_exports` reads from that staged copy, into `dest_root`.
    bool copy_pack_to(const std::filesystem::path& dest_root,
                      const DeclaredExports& declared_exports, std::string& error,
                      const ContentCopyOptions& options = {}) const;
    /// Copies further paths (files or directories) from the opened pack root
    /// into `dest_root`, which must not already hold them. A missing path is
    /// skipped.
    bool copy_paths_to(const std::filesystem::path& dest_root, const std::vector<std::string>& rels,
                       std::string& error) const;

    /// Copies `pulp.package.json` and the given declared exports from the
    /// opened pack root into `dest_root` (copy_content_pack_files, opened).
    bool copy_declared_to(const std::filesystem::path& dest_root,
                          const std::vector<std::string>& declared_paths, std::string& error,
                          const ContentCopyOptions& options = {}) const;

  private:
    std::filesystem::path input_;
    std::filesystem::path path_;
    Kind kind_ = Kind::missing;
    int fd_ = -1;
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

/// The reserved directory, directly under `Content/<plugin>/`, that holds
/// stages. Every inventory reader skips entries whose name starts with
/// `.pulp-content-` in any letter case, and no plugin, package or version id
/// may use that prefix.
inline constexpr const char* kContentStagingDirName = ".pulp-content-staging";

/// Whether a name is in the installer's reserved namespace (a stage or an
/// update backup) and must not be read, or accepted, as a plugin, package or
/// version id. Other names, a leading dot included, stay valid. The prefix is
/// matched without regard to ASCII letter case, because a case-insensitive
/// volume treats `.Pulp-Content-Staging` as the staging directory itself.
inline bool is_reserved_content_name(const std::string& name) {
    static constexpr char kPrefix[] = ".pulp-content-";
    constexpr std::size_t kLength = sizeof(kPrefix) - 1;
    if (name.size() < kLength)
        return false;
    for (std::size_t i = 0; i < kLength; ++i) {
        char c = name[i];
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        if (c != kPrefix[i])
            return false;
    }
    return true;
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

/// The output paths an archive's entries take, directory entries and the
/// directories a file entry implies included. A name collides when its output
/// path is already taken, or when it or any directory above it differs only in
/// ASCII case from a path already taken: a case-insensitive volume would
/// write both to one place. Files are still created exclusively, which also
/// catches any other folding a volume does.
class ArchiveOutputClaims {
  public:
    /// True when `name` takes a new output path; false when it collides.
    bool claim(const std::string& name) {
        const auto key = archive_output_key(name);
        if (!exact_.insert(key).second)
            return false;
        for (std::size_t from = 0;;) {
            const auto slash = key.find('/', from);
            const auto prefix = key.substr(0, slash);
            const auto [it, inserted] = by_fold_.emplace(fold(prefix), prefix);
            if (!inserted && it->second != prefix)
                return false;
            if (slash == std::string::npos)
                return true;
            from = slash + 1;
        }
    }

  private:
    static std::string fold(std::string text) {
        for (auto& c : text)
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
        return text;
    }
    std::set<std::string> exact_;
    std::map<std::string, std::string> by_fold_;
};

/// The sample paths the sample banks under `bank_paths` (files, or
/// directories holding `*.bank` / `*.bank.json`) beneath `staged_root`
/// reference, whether or not those samples are there yet: the audio an install
/// copies beside the banks before it validates them. Unparseable banks are
/// skipped; validation reports them.
std::vector<std::string> referenced_bank_samples(const std::filesystem::path& staged_root,
                                                 const std::vector<std::string>& bank_paths);

/// Writes payload entry `index` of `zip` (an `mz_zip_archive*`) to a new file
/// at `dest`, created exclusively and never through a link (missing parent
/// directories are made). Two entries that a case-insensitive or normalising
/// volume folds to one name therefore cannot overwrite each other: the second
/// fails. The file takes the user's umask.
bool extract_archive_entry_exclusive(void* zip, unsigned index, const std::filesystem::path& dest,
                                     std::string& error);

/// Checks every payload entry of `zip` (an `mz_zip_archive*`) by index, the
/// way the extractor writes them, against `digests` (exact entry name to
/// `sha256-<hex>`): each payload entry needs its own listed digest and must
/// match it, and every listed name must be an entry. `files.sha256.json` and
/// directory entries are not payload. Appends one issue per problem.
bool verify_archive_entry_digests(void* zip,
                                  const std::vector<std::pair<std::string, std::string>>& digests,
                                  std::vector<std::string>& issues);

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
