// #301: FileDialog on non-Apple platforms routes through a host-
// registered Backend. Without one, calls return explicit nullopt
// so the JS bridge can distinguish "no backend installed" from
// "user cancelled the dialog".
//
// The backend API is public on every platform. Apple platforms
// ship a native built-in impl in file_dialog_mac.mm and the
// registration API is a no-op there.

#include <catch2/catch_test_macros.hpp>
#include <pulp/platform/file_dialog.hpp>
#include <pulp/platform/popup_menu.hpp>
#include <pulp/platform/reveal_in_file_manager.hpp>

#include "support/unique_temp_dir.hpp"
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

using pulp::platform::FileDialog;
using pulp::platform::FileFilter;
using pulp::platform::PopupMenu;

TEST_CASE("FileDialog has_backend reflects native vs host-registered availability",
          "[platform][file-dialog][issue-301][issue-312][issue-316]") {
    // Clean host-registered state — test suite may run in any order.
    // Post-#312 + #316: has_backend() reports true
    // unconditionally ONLY on macOS, which ships file_dialog_mac.mm.
    // iOS and non-Apple reflect the host-registered state until their
    // native impls land.
    FileDialog::clear_backend();
#if defined(__APPLE__) && TARGET_OS_OSX
    REQUIRE(FileDialog::has_backend());
#else
    REQUIRE_FALSE(FileDialog::has_backend());
#endif
}

TEST_CASE("FileDialog save_copy writes while the selected destination is owned",
          "[platform][file-dialog][save-copy]") {
    namespace fs = std::filesystem;
    const auto root = pulp::test::make_unique_temp_dir("pulp-file-dialog-save-copy");
    REQUIRE(fs::is_directory(root));
    const auto source = root / "source.vcv";
    const auto destination = root / "chosen.vcv";
    {
        std::ofstream out(source, std::ios::binary);
        out << "exact patch bytes\n";
    }

    int save_calls = 0;
    FileDialog::set_save_copy_backend([&](const std::string& source_path,
                            const std::string& title,
                            const std::vector<FileFilter>& filters,
                            const std::string& default_path,
                            const std::string& default_name,
                            std::string* error) {
        ++save_calls;
        REQUIRE(FileDialog::has_save_copy_backend());
        REQUIRE(source_path == source.string());
        REQUIRE(title == "Export patch");
        REQUIRE(filters.size() == 1);
        REQUIRE(filters.front().extensions == "vcv");
        REQUIRE(default_path == root.string());
        REQUIRE(default_name == "Named patch.vcv");
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            source_path, destination,
            std::filesystem::copy_options::overwrite_existing, ec));
        REQUIRE_FALSE(ec);
        if (error) error->clear();
        return std::optional<std::string>(destination.string());
    });
    REQUIRE(FileDialog::has_save_copy_backend());

    std::string error;
    const auto saved = FileDialog::save_copy(
        source.string(), "Export patch", {{"VCV Rack patch", "vcv"}},
        root.string(), "Named patch.vcv", &error);
    REQUIRE(saved == destination.string());
    REQUIRE(error.empty());
    REQUIRE(save_calls == 1);
    REQUIRE(fs::exists(destination));
    REQUIRE(fs::file_size(destination) == fs::file_size(source));

    std::ifstream copied(destination, std::ios::binary);
    REQUIRE(std::string(std::istreambuf_iterator<char>(copied), {}) ==
            "exact patch bytes\n");
    copied.close(); // Windows does not delete an open file
    FileDialog::clear_backend();
    fs::remove_all(root);
}

TEST_CASE("FileDialog choose_folders routes to the multi-folder handler when present",
          "[platform][file-dialog][choose-folders]") {
    FileDialog::Backend backend;
    int single_calls = 0;
    backend.choose_folder = [&](const std::string&,
                                const std::string&) -> std::optional<std::string> {
        ++single_calls;
        return "/single";
    };
    backend.choose_folders = [](const std::string& title, const std::string& dir) {
        REQUIRE(title == "Pick roots");
        REQUIRE(dir == "/start");
        return std::vector<std::string>{"/a", "/b", "/c"};
    };
    const auto folders = FileDialog::choose_folders_with(backend, "Pick roots", "/start");
    REQUIRE(folders == std::vector<std::string>{"/a", "/b", "/c"});
    REQUIRE(single_calls == 0);
}

TEST_CASE("FileDialog choose_folders falls back to the single-folder handler",
          "[platform][file-dialog][choose-folders]") {
    FileDialog::Backend backend;
    backend.choose_folder = [](const std::string&,
                               const std::string&) -> std::optional<std::string> {
        return "/only";
    };
    REQUIRE(FileDialog::choose_folders_with(backend, "t", "") == std::vector<std::string>{"/only"});

    // Cancelled single-folder dialog and a backend with no folder handler
    // both read as "nothing chosen", never as a phantom entry.
    backend.choose_folder = [](const std::string&,
                               const std::string&) -> std::optional<std::string> {
        return std::nullopt;
    };
    REQUIRE(FileDialog::choose_folders_with(backend, "t", "").empty());
    REQUIRE(FileDialog::choose_folders_with(FileDialog::Backend{}, "t", "").empty());
}

TEST_CASE("reveal_in_file_manager reports a missing path without touching the shell",
          "[platform][reveal]") {
    using pulp::platform::RevealOutcome;
    const auto root = pulp::test::make_unique_temp_dir("pulp-reveal-missing");
    REQUIRE(std::filesystem::is_directory(root));
    REQUIRE(pulp::platform::reveal_in_file_manager(root / "no-such-file.wav") ==
            RevealOutcome::not_found);
    REQUIRE(pulp::platform::reveal_in_file_manager(std::filesystem::path{}) ==
            RevealOutcome::not_found);
    std::filesystem::remove_all(root);

    REQUIRE(std::string(pulp::platform::to_string(RevealOutcome::revealed)) == "revealed");
    REQUIRE(std::string(pulp::platform::to_string(RevealOutcome::opened_containing_folder)) ==
            "opened_containing_folder");
    REQUIRE(std::string(pulp::platform::to_string(RevealOutcome::unsupported)) == "unsupported");
}

#if !defined(__APPLE__)
// Non-Apple: dialog methods route through the backend. Without one,
// every method returns an explicit no-selection. With a fake backend
// installed, calls reach the backend and its return value is passed
// back to the caller.

TEST_CASE("FileDialog non-Apple: no backend -> explicit no-selection",
          "[platform][file-dialog][issue-301]") {
    FileDialog::clear_backend();

    auto open = FileDialog::open_file("t", {}, "");
    REQUIRE_FALSE(open.has_value());

    auto many = FileDialog::open_files("t", {}, "");
    REQUIRE(many.empty());

    auto save = FileDialog::save_file("t", {}, "", "");
    REQUIRE_FALSE(save.has_value());

    auto folder = FileDialog::choose_folder("t", "");
    REQUIRE_FALSE(folder.has_value());

    REQUIRE(FileDialog::choose_folders("t", "").empty());
}

TEST_CASE("FileDialog non-Apple: installed backend without handlers fails closed",
          "[platform][file-dialog][issue-640]") {
    FileDialog::Backend b;
    FileDialog::set_backend(b);
    REQUIRE(FileDialog::has_backend());

    REQUIRE_FALSE(FileDialog::open_file("open", {}, "").has_value());
    REQUIRE(FileDialog::open_files("open-many", {}, "").empty());
    REQUIRE_FALSE(FileDialog::save_file("save", {}, "", "preset.pulp").has_value());
    REQUIRE_FALSE(FileDialog::choose_folder("folder", "").has_value());

    FileDialog::clear_backend();
    REQUIRE_FALSE(FileDialog::has_backend());
}

TEST_CASE("FileDialog non-Apple: backend routes through",
          "[platform][file-dialog][issue-301]") {
    FileDialog::Backend b;
    int open_calls = 0, open_many_calls = 0, save_calls = 0, folder_calls = 0;

    b.open_file = [&](const std::string& title, const std::vector<FileFilter>&,
                      const std::string&) {
        open_calls++;
        REQUIRE(title == "my-open");
        return std::optional<std::string>("/tmp/picked.wav");
    };
    b.open_files = [&](const std::string&, const std::vector<FileFilter>&,
                       const std::string&) {
        open_many_calls++;
        return std::vector<std::string>{"/tmp/a.wav", "/tmp/b.wav"};
    };
    b.save_file = [&](const std::string&, const std::vector<FileFilter>&,
                      const std::string&, const std::string& name) {
        save_calls++;
        REQUIRE(name == "preset.pulp");
        return std::optional<std::string>("/tmp/preset.pulp");
    };
    b.choose_folder = [&](const std::string&, const std::string&) {
        folder_calls++;
        return std::optional<std::string>("/tmp/out");
    };

    FileDialog::set_backend(b);
    REQUIRE(FileDialog::has_backend());

    auto open = FileDialog::open_file("my-open", {}, "");
    REQUIRE(open.has_value());
    REQUIRE(*open == "/tmp/picked.wav");
    REQUIRE(open_calls == 1);

    auto many = FileDialog::open_files("", {}, "");
    REQUIRE(many.size() == 2);
    REQUIRE(open_many_calls == 1);

    auto save = FileDialog::save_file("", {}, "", "preset.pulp");
    REQUIRE(save.has_value());
    REQUIRE(save_calls == 1);

    auto folder = FileDialog::choose_folder("", "");
    REQUIRE(folder.has_value());
    REQUIRE(folder_calls == 1);

    FileDialog::clear_backend();
    REQUIRE_FALSE(FileDialog::has_backend());

    // Post-clear calls fail closed (no fake-success).
    REQUIRE_FALSE(FileDialog::open_file("", {}, "").has_value());
    REQUIRE(open_calls == 1); // not called again
}

TEST_CASE("FileDialog non-Apple: backend replacement forwards arguments",
          "[platform][file-dialog][issue-640][issue-641]") {
    FileDialog::clear_backend();

    FileDialog::Backend first;
    int first_open_calls = 0;
    first.open_file = [&](const std::string&, const std::vector<FileFilter>&,
                          const std::string&) {
        first_open_calls++;
        return std::optional<std::string>("/tmp/first.wav");
    };
    FileDialog::set_backend(first);

    FileDialog::Backend replacement;
    int replacement_open_calls = 0;
    int save_calls = 0;
    int folder_calls = 0;

    replacement.open_file = [&](const std::string& title,
                                const std::vector<FileFilter>& filters,
                                const std::string& default_path) {
        replacement_open_calls++;
        REQUIRE(title == "replacement-open");
        REQUIRE(filters.size() == 2);
        REQUIRE(filters[0].description == "Audio");
        REQUIRE(filters[0].extensions == "wav;flac");
        REQUIRE(filters[1].description == "Preset");
        REQUIRE(filters[1].extensions == "pulp");
        REQUIRE(default_path == "/sessions");
        return std::optional<std::string>("/tmp/replacement.wav");
    };
    replacement.save_file = [&](const std::string& title,
                                const std::vector<FileFilter>& filters,
                                const std::string& default_path,
                                const std::string& default_name) {
        save_calls++;
        REQUIRE(title == "replacement-save");
        REQUIRE(filters.size() == 1);
        REQUIRE(filters[0].description == "Preset");
        REQUIRE(filters[0].extensions == "pulp");
        REQUIRE(default_path == "/presets");
        REQUIRE(default_name == "lead.pulp");
        return std::optional<std::string>("/tmp/lead.pulp");
    };
    replacement.choose_folder = [&](const std::string& title,
                                    const std::string& default_path) {
        folder_calls++;
        REQUIRE(title == "replacement-folder");
        REQUIRE(default_path == "/exports");
        return std::optional<std::string>("/tmp/exports");
    };
    FileDialog::set_backend(replacement);
    REQUIRE(FileDialog::has_backend());

    const std::vector<FileFilter> open_filters{
        {"Audio", "wav;flac"},
        {"Preset", "pulp"},
    };
    auto open = FileDialog::open_file("replacement-open", open_filters, "/sessions");
    REQUIRE(open.has_value());
    REQUIRE(*open == "/tmp/replacement.wav");
    REQUIRE(first_open_calls == 0);
    REQUIRE(replacement_open_calls == 1);

    auto many = FileDialog::open_files("replacement-many", open_filters, "/sessions");
    REQUIRE(many.empty());

    const std::vector<FileFilter> save_filters{{"Preset", "pulp"}};
    auto save = FileDialog::save_file("replacement-save", save_filters, "/presets", "lead.pulp");
    REQUIRE(save.has_value());
    REQUIRE(*save == "/tmp/lead.pulp");
    REQUIRE(save_calls == 1);

    auto folder = FileDialog::choose_folder("replacement-folder", "/exports");
    REQUIRE(folder.has_value());
    REQUIRE(*folder == "/tmp/exports");
    REQUIRE(folder_calls == 1);

    FileDialog::clear_backend();
    FileDialog::clear_backend();
    REQUIRE_FALSE(FileDialog::has_backend());
    REQUIRE_FALSE(FileDialog::choose_folder("replacement-folder", "/exports").has_value());
    REQUIRE(folder_calls == 1);
}
#endif // !defined(__APPLE__)

TEST_CASE("PopupMenu stores item metadata without showing native UI",
          "[platform][popup-menu][issue-640]") {
    PopupMenu menu;
    menu.add_item(7, "Enabled");
    menu.add_item(8, "Checked disabled", false, true);
    menu.add_separator();

    REQUIRE(menu.items().size() == 3);
    REQUIRE(menu.items()[0].id == 7);
    REQUIRE(menu.items()[0].label == "Enabled");
    REQUIRE(menu.items()[0].enabled);
    REQUIRE_FALSE(menu.items()[0].checked);
    REQUIRE_FALSE(menu.items()[0].is_separator);

    REQUIRE(menu.items()[1].id == 8);
    REQUIRE_FALSE(menu.items()[1].enabled);
    REQUIRE(menu.items()[1].checked);
    REQUIRE_FALSE(menu.items()[1].is_separator);

    REQUIRE(menu.items()[2].id == 0);
    REQUIRE(menu.items()[2].label.empty());
    REQUIRE(menu.items()[2].is_separator);
}

TEST_CASE("PopupMenu preserves insertion order and separator defaults",
          "[platform][popup-menu][issue-640]") {
    PopupMenu menu;
    menu.add_separator();
    menu.add_item(1, "");
    menu.add_item(42, "Muted", true, true);
    menu.add_separator();
    menu.add_item(-7, "Disabled", false, false);

    const auto& items = menu.items();
    REQUIRE(items.size() == 5);

    REQUIRE(items[0].is_separator);
    REQUIRE(items[0].id == 0);
    REQUIRE(items[0].label.empty());
    REQUIRE(items[0].enabled);
    REQUIRE_FALSE(items[0].checked);

    REQUIRE_FALSE(items[1].is_separator);
    REQUIRE(items[1].id == 1);
    REQUIRE(items[1].label.empty());
    REQUIRE(items[1].enabled);
    REQUIRE_FALSE(items[1].checked);

    REQUIRE_FALSE(items[2].is_separator);
    REQUIRE(items[2].id == 42);
    REQUIRE(items[2].label == "Muted");
    REQUIRE(items[2].enabled);
    REQUIRE(items[2].checked);

    REQUIRE(items[3].is_separator);
    REQUIRE(items[3].id == 0);
    REQUIRE(items[3].label.empty());

    REQUIRE_FALSE(items[4].is_separator);
    REQUIRE(items[4].id == -7);
    REQUIRE(items[4].label == "Disabled");
    REQUIRE_FALSE(items[4].enabled);
    REQUIRE_FALSE(items[4].checked);
}

#if !defined(__APPLE__)
TEST_CASE("PopupMenu non-Apple stub returns no selection",
          "[platform][popup-menu][issue-640]") {
    PopupMenu menu;
    menu.add_item(1, "One");

    REQUIRE_FALSE(menu.show(10.0f, 20.0f).has_value());
    REQUIRE_FALSE(menu.show_at_view(nullptr).has_value());
}
#endif

TEST_CASE("FileDialog backend registration is safe to call on any platform",
          "[platform][file-dialog][issue-301][issue-312]") {
    // Just register + clear — must not throw or crash on any platform
    // even if the native impl is in the .mm file.
    FileDialog::Backend b;
    b.open_file = [](const std::string&, const std::vector<FileFilter>&,
                     const std::string&) {
        return std::optional<std::string>(std::nullopt);
    };
    FileDialog::set_backend(b);
    FileDialog::clear_backend();
    // Post-#312 + #316: has_backend() is true only on macOS (native
    // impl); iOS and non-Apple reflect host-registered state.
#if defined(__APPLE__) && TARGET_OS_OSX
    REQUIRE(FileDialog::has_backend());
#else
    REQUIRE_FALSE(FileDialog::has_backend());
#endif
}

TEST_CASE("FileDialog backend preserves the original aggregate callback order",
          "[platform][file-dialog][save-copy]") {
#if defined(__clang__)
#  pragma clang diagnostic push
#  pragma clang diagnostic ignored "-Wmissing-field-initializers"
#endif
    FileDialog::Backend backend{
        {}, {}, {},
        [](const std::string&, const std::string&) {
            return std::optional<std::string>("/tmp/folder");
        }};
#if defined(__clang__)
#  pragma clang diagnostic pop
#endif
    REQUIRE(backend.choose_folder);
}

#if !defined(__APPLE__)
TEST_CASE("FileDialog native install preserves a host save-copy backend",
          "[platform][file-dialog][save-copy]") {
    int calls = 0;
    FileDialog::set_save_copy_backend(
        [&](const std::string&, const std::string&,
            const std::vector<FileFilter>&, const std::string&,
            const std::string&, std::string*) {
            ++calls;
            return std::optional<std::string>("/tmp/host-copy");
        });
    (void)FileDialog::install_native_backend();
    REQUIRE(FileDialog::save_copy("source", "title", {}, {}, {}, nullptr) ==
            "/tmp/host-copy");
    REQUIRE(calls == 1);
    FileDialog::clear_backend();
}
#endif

#if defined(_WIN32)
// W5: Windows ships a built-in IFileDialog backend (file_dialog_win.cpp),
// installed opt-in via install_native_backend() — mirroring the Linux portal
// backend. We verify the install wiring (has_backend() flips true, idempotent,
// host backend preserved) WITHOUT calling a native dialog method, since
// IFileDialog is interactive and would block CI. The COM dialog code itself is
// compile-verified by the Windows build lanes.
TEST_CASE("FileDialog Windows: install_native_backend installs the IFileDialog backend",
          "[platform][file-dialog][windows][issue-301]") {
    FileDialog::clear_backend();
    REQUIRE_FALSE(FileDialog::has_backend());

    REQUIRE(FileDialog::install_native_backend());
    REQUIRE(FileDialog::has_backend());
    // Idempotent — a second call leaves it installed.
    REQUIRE(FileDialog::install_native_backend());
    REQUIRE(FileDialog::has_backend());

    // A host-registered backend is preserved (install must not clobber it).
    FileDialog::clear_backend();
    FileDialog::Backend host;
    host.open_file = [](const std::string&, const std::vector<FileFilter>&,
                        const std::string&) {
        return std::optional<std::string>("C:/host/picked.wav");
    };
    FileDialog::set_backend(host);
    REQUIRE(FileDialog::install_native_backend());
    auto picked = FileDialog::open_file("t", {}, "");  // routes to host, no native dialog
    REQUIRE(picked.has_value());
    REQUIRE(*picked == "C:/host/picked.wav");

    FileDialog::clear_backend();
}
#endif  // _WIN32
