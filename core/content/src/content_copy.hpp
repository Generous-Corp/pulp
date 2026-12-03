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
// A symlink anywhere in the pack is refused, and so is a regular file with
// more than one hard link: another name for it can sit outside the pack, and
// no path check can tell the two apart. On POSIX every source is opened
// relative to the pack root without following links, its type and link count
// are checked on the opened descriptor, and the bytes are read from that same
// descriptor, so a source swapped after the scan cannot admit unchecked bytes.

namespace pulp::state {

/// Options for copy_content_pack_files.
struct ContentCopyOptions {
    /// Called once after every source passed the scan and before the first
    /// byte is copied. Tests use it to change the pack between the two.
    std::function<void()> after_scan;
};

/// Test seam: when set, every copy made without its own `after_scan` calls it
/// at that point, so a test can change a pack between validation and copy
/// through the public install entry points. Not thread-safe; tests only.
void set_content_copy_after_scan_for_testing(std::function<void()> hook);

/// Copies `pulp.package.json` and every declared export path (a file, or a
/// directory copied recursively) from `source_root` into `dest_root`.
/// Returns false with `error` set when the pack holds a link, a source cannot
/// be read, or the destination cannot be written. A refusal during the copy
/// can leave a partial `dest_root`; callers discard it.
bool copy_content_pack_files(const std::filesystem::path& source_root,
                             const std::filesystem::path& dest_root,
                             const std::vector<std::string>& declared_paths, std::string& error,
                             const ContentCopyOptions& options = {});

/// A private directory a pack is staged in before it is published.
///
/// It is created exclusively (owner-only, never an existing entry) under
/// `<data_root>/.pulp-content-staging`: outside the `Content` tree every
/// inventory reader walks, so a list, a preset scan or an index rebuild never
/// sees a stage, and on the install's own volume, so publication is one
/// rename. A staging parent that is a symlink is refused. Unless it was
/// published, the stage is removed on destruction, and so is every directory
/// create() made for it that is empty by then: a refused install leaves a fresh
/// data root as it found it.
class ContentStage {
  public:
    ContentStage() = default;
    ContentStage(const ContentStage&) = delete;
    ContentStage& operator=(const ContentStage&) = delete;
    ~ContentStage();

    bool create(const std::filesystem::path& data_root, std::string& error);
    const std::filesystem::path& path() const {
        return stage_;
    }
    /// Moves the stage to `dest`, which must not exist, by one rename. Any
    /// failure is reported; nothing is copied into `dest` piecemeal.
    bool publish(const std::filesystem::path& dest, std::string& error);

  private:
    std::filesystem::path stage_;
    std::vector<std::filesystem::path> created_;
    bool published_ = false;
};

} // namespace pulp::state
